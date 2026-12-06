#!/bin/sh
# Compila los shaders con la misma cadena que usara el backend deko3d de RT64:
#   HLSL -> dxc -> SPIR-V -> spirv_cross_dksh -> GLSL + .map -> uam -> DKSH
# Variables: DXC (ruta a dxc-linux), DKSH_TOOL (ruta a spirv_cross_dksh), UAM (por defecto uam)
set -eu

HERE=$(cd "$(dirname "$0")" && pwd)
: "${DXC:?Define DXC con la ruta a dxc}"
: "${DKSH_TOOL:?Define DKSH_TOOL con la ruta a spirv_cross_dksh}"
UAM=${UAM:-uam}

# Opciones SPIR-V iguales a las de RT64 (DXC_SPV_OPTS)
DXC_SPV_OPTS="-spirv -fspv-target-env=vulkan1.0 -fvk-use-dx-layout"

OUT_ROMFS="$HERE/romfs/shaders"
OUT_TMP="$HERE/build/shaders"
mkdir -p "$OUT_ROMFS" "$OUT_TMP"

# nombre  perfil  entrada  etapa-uam
build() {
    name=$1 profile=$2 entry=$3 stage=$4
    echo "== $name ($stage)"
    "$DXC" $DXC_SPV_OPTS -T "$profile" -E "$entry" "$HERE/shaders/$name.hlsl" -Fo "$OUT_TMP/$name.spv"
    "$DKSH_TOOL" "$OUT_TMP/$name.spv" "$OUT_TMP/$name.glsl" "$OUT_ROMFS/$name.map"
    cat "$OUT_TMP/$name.glsl" "$OUT_ROMFS/$name.map"
    "$UAM" -s "$stage" -o "$OUT_ROMFS/$name.dksh" "$OUT_TMP/$name.glsl"
}

build test_cs       cs_6_0 CSMain comp
build bindless_cs   cs_6_0 CSMain comp
build division_cs   cs_6_0 CSMain comp
build fullscreen_vs vs_6_0 VSMain vert
build color_ps      ps_6_0 PSMain frag

ls -l "$OUT_ROMFS"
