#!/bin/bash
# =============================================================================
# make_live2d_folder.command — 把一个 Live2D 模型文件夹烘焙成 P4 可用数据
#
# 用法（推荐）：在 Finder 里把模型文件夹拖到这个脚本上。
# 也可以在终端执行：
#   ./tools/make_live2d_folder.command <模型文件夹路径> [贴图边长，默认512] [输出名/符号前缀]
#
# 它会自动在模型文件夹旁边生成一个 <模型名>_data/ 文件夹（结构与固件里的
# main/live2d/hiyori_data/ 一致）：
#   <模型名>_data/
#   ├── <模型名>_data.h / .c    C 数组打包（对应 hiyori_data.c/h）
#   └── data/
#       ├── <模型名>.l2d        模型网格 + 形变权重
#       ├── <模型名>_tex.rgb565 贴图页 0 颜色（RGB565）
#       ├── <模型名>_tex.alpha  贴图页 0 alpha
#       └── <模型名>_tex1.*     贴图页 1（如果模型有两页贴图，如官方 Haru）
#
# 模型文件夹需要包含 .moc3 和 texture_*.png（标准 Cubism 目录结构）。
# =============================================================================
set -e

# 脚本所在目录的上一级（项目根目录），用来定位 tools/ 和 Cubism SDK
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"

MODEL_DIR="$1"
TEX_SZ="${2:-512}"
# 可选第三个参数：输出名（同时作为 C 符号前缀与 <名>_data/ 目录名）。
# 固件固定引用 hiyori_data.h，所以烤 hiyori 时要传 hiyori。
OUT_NAME="$3"

if [ -z "$MODEL_DIR" ]; then
    echo "用法：把 Live2D 模型文件夹拖到这个脚本上，或："
    echo "  $0 <模型文件夹路径> [贴图边长] [输出名/符号前缀]"
    exit 1
fi
MODEL_DIR="$(cd "$MODEL_DIR" && pwd)"

# ---- 找 .moc3 ----
MOC3=""
while IFS= read -r m; do
    if [ -z "$MOC3" ]; then MOC3="$m"; fi
done < <(find "$MODEL_DIR" -name '*.moc3' -type f | sort)
if [ -z "$MOC3" ]; then
    echo "错误：在 $MODEL_DIR 里没有找到 .moc3"
    exit 1
fi

# 如果文件夹名与某个 moc3 同名，优先选它
FDIR="$(basename "$MODEL_DIR")"
while IFS= read -r m; do
    if [ "$(basename "$m" .moc3)" = "$FDIR" ]; then MOC3="$m"; fi
done < <(find "$MODEL_DIR" -name '*.moc3' -type f)

# ---- 模型名（清洗成合法 C 标识符前缀）----
NAME="$(basename "$MOC3" .moc3)"
NAME="$(echo "$NAME" | sed 's/[^A-Za-z0-9_]/_/g')"

# 输出名 / C 符号前缀（默认沿用 moc3 名；固件固定用 hiyori，所以烤 hiyori 要传 hiyori）
OUT_NAME="$(echo "${OUT_NAME:-$NAME}" | sed 's/[^A-Za-z0-9_]/_/g')"
case "$OUT_NAME" in
    [A-Za-z_]*) ;;
    *) echo "错误：输出名 '$OUT_NAME' 不是合法的 C 标识符"; exit 1 ;;
esac
# 之后所有文件名都用输出名，这样固件端就是 <输出名>_data/{<输出名>_data.c, data/<输出名>.l2d}
NAME="$OUT_NAME"

# ---- 找贴图 ----
TEXS=()
while IFS= read -r t; do TEXS+=("$t"); done < <(find "$MODEL_DIR" -name 'texture_*.png' -type f | sort)
if [ ${#TEXS[@]} -eq 0 ]; then
    while IFS= read -r t; do TEXS+=("$t"); done < <(find "$MODEL_DIR" -name '*.png' -type f | sort)
fi

echo "=============================================="
echo " Live2D 文件夹 -> P4 数据"
echo "   模型 : $NAME  ($MOC3)"
echo "   贴图 : ${#TEXS[@]} 张，边长 ${TEX_SZ}"
echo "   输出 : $(dirname "$MODEL_DIR")/${NAME}_data"
echo "=============================================="
for t in "${TEXS[@]}"; do echo "       $t"; done

if [ ${#TEXS[@]} -eq 0 ]; then
    echo "错误：在 $MODEL_DIR 里没有找到 texture_*.png"
    exit 1
fi

OUT="$(dirname "$MODEL_DIR")/${NAME}_data"
DATADIR="$OUT/data"
mkdir -p "$DATADIR"

# ---- 编译 bake_moc3（macOS，链接官方 Cubism Core）----
SDK="$ROOT/CubismSdkForNative-5-r.5"
CORE_INC="$SDK/Core/include"
ARCH="$(uname -m)"
if [ "$ARCH" = "arm64" ]; then
    CORE_LIB="$SDK/Core/lib/macos/arm64/libLive2DCubismCore.a"
else
    CORE_LIB="$SDK/Core/lib/macos/x86_64/libLive2DCubismCore.a"
fi
cc -O2 -I "$CORE_INC" tools/bake_moc3.c "$CORE_LIB" -o tools/bake_moc3

# ---- 1) 烘焙 .moc3 -> .l2d ----
echo "[1/4] 烘焙模型 -> $DATADIR/$NAME.l2d"
BAKE_LOG="$(tools/bake_moc3 "$MOC3" "$DATADIR/$NAME.l2d" 2>&1)"
echo "$BAKE_LOG"

# moc3 引用了哪几页贴图就只导出哪几页：文件夹里可能多放了一张没被引用的
# texture_NN.png，照单全收会让固件按错误的页号去采样。
TEXPAGES="$(printf '%s\n' "$BAKE_LOG" | sed -n 's/^texpages=//p' | tail -n 1)"
if [ -n "$TEXPAGES" ]; then
    FILTERED=()
    for t in "${TEXS[@]}"; do
        n="$(basename "$t" | sed -n 's/.*texture_\([0-9][0-9]*\).*/\1/p')"
        [ -z "$n" ] && n=0
        # texture_00.png must compare equal to texpages=0, so drop leading zeros
        n="$((10#$n))"
        case ",$TEXPAGES," in *",$n,"*) FILTERED+=("$t") ;; esac
    done
    if [ ${#FILTERED[@]} -gt 0 ]; then
        if [ ${#FILTERED[@]} -ne ${#TEXS[@]} ]; then
            echo "   贴图: moc3 只引用 [$TEXPAGES]，忽略 $(( ${#TEXS[@]} - ${#FILTERED[@]} )) 个未使用的 PNG"
        fi
        TEXS=("${FILTERED[@]}")
    fi
fi

# ---- 2) 贴图 -> RGB565 + Alpha ----
echo "[2/4] 转换贴图 page 0"
python3 tools/convert_texture.py "${TEXS[0]}" "$DATADIR/${NAME}_tex" "$TEX_SZ"

EXTRA_ARGS=""
if [ ${#TEXS[@]} -ge 2 ]; then
    echo "[2/4] 转换贴图 page 1"
    python3 tools/convert_texture.py "${TEXS[1]}" "$DATADIR/${NAME}_tex1" "$TEX_SZ"
    EXTRA_ARGS="$DATADIR/${NAME}_tex1.rgb565 $DATADIR/${NAME}_tex1.alpha"
fi
if [ ${#TEXS[@]} -ge 3 ]; then
    echo "[2/4] 转换贴图 page 2"
    python3 tools/convert_texture.py "${TEXS[2]}" "$DATADIR/${NAME}_tex2" "$TEX_SZ"
    EXTRA_ARGS="$EXTRA_ARGS $DATADIR/${NAME}_tex2.rgb565 $DATADIR/${NAME}_tex2.alpha"
fi

# ---- 3) 烘焙动作（motion3.json -> .motion 采样；idle 放第一，其余是 tap）----
MOTION_JSONS=()
while IFS= read -r mj; do MOTION_JSONS+=("$mj"); done < <(find "$MODEL_DIR" -name '*idle*.motion3.json' -type f | sort)
while IFS= read -r mj; do
    case "$(basename "$mj")" in *idle*) continue ;; esac
    MOTION_JSONS+=("$mj")
done < <(find "$MODEL_DIR" -name '*.motion3.json' -type f | sort)
if [ ${#MOTION_JSONS[@]} -gt 0 ]; then
    # CubismPose 表：优先用 model3.json 的 FileReferences.Pose，
    # 否则取最浅一层的 *.pose3.json（和转换器 GUI 的 discover_model 一致）。
    POSE_JSON=""
    MODEL3="$(find "$MODEL_DIR" -maxdepth 1 -name '*.model3.json' -type f | head -n 1)"
    if [ -n "$MODEL3" ]; then
        POSE_JSON="$(python3 -c '
import json, os, sys
p = sys.argv[1]
try:
    d = json.load(open(p, encoding="utf-8"))
except Exception:
    sys.exit(0)
rel = (d.get("FileReferences") or {}).get("Pose")
if rel:
    q = os.path.normpath(os.path.join(os.path.dirname(p), rel.replace("\\", "/")))
    if os.path.exists(q):
        print(q)
' "$MODEL3")"
    fi
    if [ -z "$POSE_JSON" ]; then
        POSE_JSON="$(find "$MODEL_DIR" -name '*.pose3.json' -type f | awk '{print length, $0}' | sort -n | cut -d' ' -f2- | head -n 1)"
    fi

    echo "[3/4] 烘焙动作 -> $DATADIR/$NAME.motion (${#MOTION_JSONS[@]} 个)"
    if [ -n "$POSE_JSON" ]; then
        echo "       pose : $POSE_JSON"
        python3 tools/bake_motion.py "$DATADIR/$NAME.l2d" \
            "$DATADIR/$NAME.l2d.parts" "$DATADIR/$NAME.motion" \
            --pose "$POSE_JSON" "${MOTION_JSONS[@]}"
    else
        python3 tools/bake_motion.py "$DATADIR/$NAME.l2d" \
            "$DATADIR/$NAME.l2d.parts" "$DATADIR/$NAME.motion" "${MOTION_JSONS[@]}"
    fi
else
    echo "[3/4] 未找到 motion3.json，跳过动作烘焙"
fi

# ---- 4) 打包成 C 数组（放在 <模型名>_data/ 顶层，对应 hiyori_data.c/h）----
echo "[4/4] 生成 $OUT/${NAME}_data.h / .c"
python3 tools/gen_model_data.py "$NAME" "$OUT" \
    "$DATADIR/$NAME.l2d" "$DATADIR/${NAME}_tex.rgb565" "$DATADIR/${NAME}_tex.alpha" $EXTRA_ARGS

echo ""
echo "完成！数据在：$OUT"
echo "   结构："
echo "   $OUT/"
ls -1 "$OUT" | sed 's/^/     /'
echo "   $DATADIR/"
ls -1 "$DATADIR" | sed 's/^/     /'
