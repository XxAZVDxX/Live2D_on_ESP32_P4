"""
PlatformIO pre-script: let the SDMMC read path use PSRAM for its temporary DMA
buffer, mirroring what the write path already does.

The problem
-----------
Reading a file from the SD card intermittently fails with

    E dma_utils: esp_dma_capable_malloc(181): Not enough heap memory
    E diskio_sdmmc: sdmmc_read_blocks failed (0x101)

and the whole model load falls apart: texture page 2 is missing (the drawables
are clamped to page 0 and render with the wrong texture) and the baked idle
motion cannot be read.

`sdmmc_read_sectors()` cannot hand an arbitrary buffer to the controller, so
when the caller's buffer is not usable it allocates a single-block temporary
buffer and copies through it:

    err = esp_dma_capable_malloc(block_size, &dma_mem_info, &tmp_buf, &actual_size);

`dma_mem_info` comes straight from `card->host.get_dma_info()`, which is
`sdmmc_host_get_dma_info()` in `sdmmc_host.c`:

    dma_mem_info->extra_heap_caps = MALLOC_CAP_DMA;
    dma_mem_info->dma_alignment_bytes = 4;

`esp_dma_capable_malloc()` therefore ends up calling

    heap_caps_aligned_alloc(64, 512, MALLOC_CAP_DMA)

which is served exclusively by the internal DMA heap. On this board that heap
is only ~132 KB and is shared with the SDIO transport of the hosted Wi-Fi
driver, so it is routinely exhausted. The write path never hits this.

Why the obvious fixes do not work
---------------------------------
* `sdmmc_write_sectors()` - the *write* path - looks almost identical but has
  two extra lines right after `get_dma_info()`:

      #ifdef SOC_SDMMC_PSRAM_DMA_CAPABLE
          dma_mem_info.extra_heap_caps |= MALLOC_CAP_SPIRAM;
      #endif

  so `esp_dma_capable_malloc()` sees `MALLOC_CAP_SPIRAM`, takes the
  `cache_flags |= MALLOC_CAP_SPIRAM` branch, drops `MALLOC_CAP_DMA` (the heap
  allocator has no `MALLOC_CAP_DMA | MALLOC_CAP_SPIRAM` region) and allocates
  128-byte aligned memory from PSRAM. The write path then clears the bit again
  before allocating, purely because it wants the allocator to place the buffer
  where it fits best. The read path is missing the *first* half of that pair:
  it never raises the bit, so the allocation is pinned to internal RAM.
  This is an upstream asymmetry, not an intentional restriction.

* Raising these buffers' alignment at the call sites (`malloc()` only ever asks
  for 4-byte alignment, so a "512 bytes is a power of two" argument does not
  make them DMA-safe) would only make *more* allocations take the temporary
  buffer path. It cannot widen the pool that path allocates from.

* Moving the FATFS runtime buffers (`fs->win`, `fp->buf`) out of internal RAM
  does not help either: when the read is not on a sector boundary, FATFS reads
  a whole sector into its own buffer first, and *that* buffer still has to pass
  through this same temporary-buffer allocation.

The fix
-------
Restore the symmetry: raise `MALLOC_CAP_SPIRAM` on the read path's DMA memory
info exactly like the write path does.

This is deliberately the smallest possible change - two lines inserted, nothing
else touched:

* `esp_dma_is_buffer_alignment_satisfied()` inspects the *pointer* via
  `esp_ptr_external_ram()`, not `extra_heap_caps`, so raising the bit does not
  change the verdict for any buffer that is already accepted today. A buffer in
  internal RAM is still checked against the 64-byte internal cache line.
* PSRAM buffers stay cache-coherent: `sdmmc_host_do_transaction()` calls
  `esp_cache_msync()` (C2M before the transfer, M2C after) on `cmdinfo->data`
  unconditionally, and on the ESP32-P4 `SOC_CACHE_INTERNAL_MEM_VIA_L1CACHE` is
  1, so both calls are compiled in.
* `extra_heap_caps` is a local variable, so nothing leaks into other transfers.
* The `if (err != ESP_OK) return err;` guard below stays in place: if PSRAM is
  also exhausted the call still fails cleanly instead of producing stale data.

On the ESP32-P4 `SOC_SDMMC_PSRAM_DMA_CAPABLE` is 1, so the inserted `#ifdef`
does take effect. The file belongs to the shared `framework-espidf` package
rather than to this repository, so the edit is re-applied by this script on
every build instead of being committed.
"""

import os
import re
import sys

Import("env")  # noqa: F821  (injected by PlatformIO)

SOURCE = os.path.join("components", "sdmmc", "sdmmc_cmd.c")

MARKER = "patch_sdmmc_read"

# `sdmmc_cmd.c` calls `get_dma_info()` four times (write, and twice more for the
# controller setup), and only the read path passes `dst` to
# `esp_dma_is_buffer_alignment_satisfied()`. Anchoring on that pair therefore
# matches exactly one place.
PATTERN = re.compile(
    r"(^[ \t]*card->host\.get_dma_info\(card->host\.slot, &dma_mem_info\);\n)"
    r"([ \t]*if \(esp_dma_is_buffer_alignment_satisfied\(dst, block_size \* block_count, dma_mem_info\))",
    re.MULTILINE,
)

REPLACEMENT = (
    r"\1"
    "#ifdef SOC_SDMMC_PSRAM_DMA_CAPABLE\n"
    "    /* %s: keep this in sync with sdmmc_write_sectors(). It lets the\n"
    "     * temporary DMA buffer below come from PSRAM instead of the small\n"
    "     * internal DMA heap. */\n"
    "    dma_mem_info.extra_heap_caps |= MALLOC_CAP_SPIRAM;\n"
    "#endif\n"
    r"\2"
) % MARKER


def _source_path():
    """Locate sdmmc_cmd.c inside the installed framework-espidf package."""
    bases = []

    try:
        package_dir = env.PioPlatform().get_package_dir("framework-espidf")  # noqa: F821
    except Exception:  # the package may simply not be installed
        package_dir = None
    if package_dir:
        bases.append(package_dir)

    idf_path = env.subst("$IDF_PATH") or os.environ.get("IDF_PATH", "")  # noqa: F821
    if idf_path:
        bases.append(idf_path)

    for base in bases:
        source = os.path.join(base, SOURCE)
        if os.path.isfile(source):
            return source

    return None


def _run():
    source = _source_path()
    if not source:
        sys.stderr.write(
            "patch_sdmmc_read: cannot locate %s in the framework-espidf package, skipping\n"
            % SOURCE
        )
        return

    with open(source, "r", encoding="utf8") as fp:
        content = fp.read()

    if MARKER in content:
        print("patch_sdmmc_read: %s is already patched" % source)
        return

    patched, count = PATTERN.subn(REPLACEMENT, content)
    if count != 1:
        sys.stderr.write(
            "patch_sdmmc_read: unexpected sdmmc_read_sectors() body in %s, leaving it untouched\n"
            % source
        )
        return

    with open(source, "w", encoding="utf8") as fp:
        fp.write(patched)

    print("patch_sdmmc_read: allowed PSRAM for the SDMMC read DMA buffer in %s" % source)


_run()
