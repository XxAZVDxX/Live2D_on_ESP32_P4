import os
from pathlib import Path

Import("env")

platform = env.PioPlatform()
package_dir = platform.get_package_dir("toolchain-riscv32-esp")
core_dir = Path(env.subst("$PROJECT_CORE_DIR"))
toolchain_roots = []
if package_dir:
    toolchain_roots.append(Path(package_dir))
toolchain_roots.append(core_dir / "tools" / "toolchain-riscv32-esp")

toolchain_bin = None
for root in toolchain_roots:
    for candidate in (root / "bin", root / "riscv32-esp-elf" / "bin"):
        if (candidate / "riscv32-esp-elf-gcc").is_file():
            toolchain_bin = candidate
            break
    if toolchain_bin:
        break

if not toolchain_bin:
    raise RuntimeError("Could not find riscv32-esp-elf-gcc in the PlatformIO toolchain package")

sysroot = toolchain_bin.parent / "riscv32-esp-elf"
cxx_version_dirs = [
    path.parent for path in (sysroot / "include" / "c++").glob("*/cmath")
]
if cxx_version_dirs:
    cxx_version_dir = cxx_version_dirs[0]
    cxx_paths = [
        str(cxx_version_dir),
        str(cxx_version_dir / "riscv32-esp-elf"),
        str(cxx_version_dir / "backward"),
    ]
    env.PrependENVPath("CPLUS_INCLUDE_PATH", os.pathsep.join(cxx_paths))
    os.environ["CPLUS_INCLUDE_PATH"] = os.pathsep.join(
        (*cxx_paths, os.environ.get("CPLUS_INCLUDE_PATH", ""))
    )

alias_dir = Path(env.subst("$PROJECT_BUILD_DIR")) / "riscv-toolchain-bin"
assembler = toolchain_bin / "riscv32-esp-elf-as"
if assembler.is_file() and not (toolchain_bin / "as").exists():
    alias_dir.mkdir(parents=True, exist_ok=True)
    for target_tool in toolchain_bin.glob("riscv32-esp-elf-as*"):
        alias_name = target_tool.name.removeprefix("riscv32-esp-elf-")
        alias = alias_dir / alias_name
        if alias.exists() and not alias.is_symlink():
            raise RuntimeError("Refusing to replace non-symlink toolchain alias: %s" % alias)
        if alias.is_symlink():
            alias.unlink()
        alias.symlink_to(target_tool)
    env.PrependENVPath("PATH", str(alias_dir))
    os.environ["PATH"] = str(alias_dir) + os.pathsep + os.environ.get("PATH", "")

env.PrependENVPath("PATH", str(toolchain_bin))
os.environ["PATH"] = str(toolchain_bin) + os.pathsep + os.environ.get("PATH", "")
print("prepare_pio_riscv_toolchain: using %s" % toolchain_bin)
