#!/usr/bin/env bash
set -euo pipefail

PROJ_WSL="/mnt/c/Users/tanak/source/repos/signalis-dlaa"
PROJ_WIN='C:\Users\tanak\source\repos\signalis-dlaa'

MSVC_DIR="/mnt/c/Program Files/Microsoft Visual Studio/18/Community/VC/Tools/MSVC/14.44.35207"
MSVC_WIN='C:\Program Files\Microsoft Visual Studio\18\Community\VC\Tools\MSVC\14.44.35207'
SDK_INC='C:\Program Files (x86)\Windows Kits\10\Include\10.0.26100.0'
SDK_LIB='C:\Program Files (x86)\Windows Kits\10\Lib\10.0.26100.0'

CL="$MSVC_DIR/bin/Hostx64/x64/cl.exe"
LINK="$MSVC_DIR/bin/Hostx64/x64/link.exe"

CFLAGS=(
    /nologo /c /std:c++20 /EHsc /O2 /MD /W3
    /I"$MSVC_WIN\include"
    /I"$SDK_INC\ucrt"
    /I"$SDK_INC\shared"
    /I"$SDK_INC\um"
    /I"$SDK_INC\winrt"
    /I"$PROJ_WIN\third_party"
    /I"$PROJ_WIN\third_party\reshade"
    /I"$PROJ_WIN\third_party\ffx_api"
    /I"$PROJ_WIN\third_party\ngx"
)

LFLAGS=(
    /nologo
    /LIBPATH:"$MSVC_WIN\lib\x64"
    /LIBPATH:"$SDK_LIB\ucrt\x64"
    /LIBPATH:"$SDK_LIB\um\x64"
)

TARGET="${1:-probe_fsr4}"
cd "$PROJ_WSL/build"

compile_obj() {
    local name="$1"
    timeout 30 "$CL" "${CFLAGS[@]}" /Fo:"$PROJ_WIN\\build\\${name}.obj" "$PROJ_WIN\\src\\${name}.cpp" </dev/null
}

if [ "$TARGET" = "probe_fsr4" ]; then
    compile_obj probe_fsr4
    timeout 30 "$LINK" "${LFLAGS[@]}" /OUT:"$PROJ_WIN\build\probe_fsr4.exe" \
        "$PROJ_WIN\build\probe_fsr4.obj" d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib </dev/null
elif [ "$TARGET" = "probe_addon" ]; then
    compile_obj probe_addon
    timeout 30 "$LINK" "${LFLAGS[@]}" /DLL /OUT:"$PROJ_WIN\build\signalis_probe.addon64" \
        "$PROJ_WIN\build\probe_addon.obj" d3d11.lib dxgi.lib user32.lib ole32.lib </dev/null
elif [ "$TARGET" = "signalis_dlaa" ]; then
    OBJS=()
    for f in signalis_dlaa d3d12_interop fsr4_backend dlss_backend il2cpp_bridge; do
        if [ -f "$PROJ_WSL/src/${f}.cpp" ]; then
            compile_obj "$f"
            OBJS+=("$PROJ_WIN\\build\\${f}.obj")
        fi
    done
    timeout 30 "$LINK" "${LFLAGS[@]}" /DLL /OUT:"$PROJ_WIN\build\signalis-dlaa.addon64" \
        "${OBJS[@]}" d3d11.lib d3d12.lib dxgi.lib d3dcompiler.lib user32.lib ole32.lib </dev/null
else
    echo "Unknown target: $TARGET"
    exit 1
fi
