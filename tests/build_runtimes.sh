#!/usr/bin/env bash
set -euo pipefail

arch="x64"
root="$PWD/test-runtimes"

while [ "$#" -gt 0 ]; do
    case "$1" in
        --arch)
            arch="$2"
            shift 2
            ;;
        --root)
            root="$2"
            shift 2
            ;;
        *)
            echo "unknown argument: $1" >&2
            exit 1
            ;;
    esac
done

case "$arch" in
    x64|x86|arm64|arm) ;;
    *)
        echo "unsupported architecture: $arch" >&2
        exit 1
        ;;
esac

mkdir -p "$root"
root="$(cd "$root" && pwd)"

temp_base="${RUNNER_TEMP:-$(mktemp -d)}"
work="$temp_base/selenite-runtimes-$arch"
mkdir -p "$work"

fetch_git() {
    local dir="$1"
    local url="$2"
    local ref="$3"
    if [ -d "$dir/.git" ] && [ -n "$(ls -A "$dir" 2>/dev/null)" ]; then
        return
    fi
    git init -q "$dir"
    git -C "$dir" remote add origin "$url"
    git -C "$dir" fetch -q --depth 1 origin "$ref"
    git -C "$dir" checkout -q --detach FETCH_HEAD
}

fetch_lua() {
    local version="$1"
    local src="$2"
    if [ -d "$src/src" ]; then
        return
    fi
    local archive="$work/lua-$version.tar.gz"
    if [ ! -f "$archive" ]; then
        curl -fsSL "https://www.lua.org/ftp/lua-$version.tar.gz" -o "$archive"
    fi
    tar -xzf "$archive" -C "$work"
}

cc="${CC:-gcc}"
cxx="${CXX:-g++}"
host_cc="${HOST_CC:-gcc}"
cc_flags=(-O2 -fPIC -shared -DLUA_USE_LINUX)
if [ "$arch" = "x86" ]; then
    cc_flags+=(-m32)
fi

for spec in "5.1.5:lua51" "5.2.4:lua52" "5.3.6:lua53" "5.4.7:lua54" "5.5.1:lua55"; do
    version="${spec%%:*}"
    name="${spec##*:}"
    dir_name="lua-$version"
    src="$work/$dir_name"
    fetch_lua "$version" "$src"
    out_dir="$root/$dir_name"
    mkdir -p "$out_dir"
    out="$out_dir/lib$name.so"
    files=()
    while IFS= read -r file; do
        files+=("$file")
    done < <(find "$src/src" -maxdepth 1 -name '*.c' ! -name 'lua.c' ! -name 'luac.c' ! -name 'print.c' | sort)
    "$cc" "${cc_flags[@]}" -I"$src/src" "${files[@]}" -o "$out" -lm -ldl
done

luajit_commit="${LUAJIT_COMMIT:-b82d612fe6d4d9901e63cb9fb9d7ddd201b03180}"
luajit_src="$work/LuaJIT"
fetch_git "$luajit_src" "https://github.com/LuaJIT/LuaJIT.git" "$luajit_commit"
luajit_cc="$cc"
if [ -z "${CROSS:-}" ] && [ "$arch" = "arm" ]; then
    cc_name="${cc##*/}"
    case "$cc_name" in
        arm-linux-gnueabihf-*) CROSS="${cc_name%gcc}" ;;
    esac
fi
if [ -n "${CROSS:-}" ]; then
    cc_name="${cc##*/}"
    case "$cc_name" in
        "$CROSS"*) luajit_cc="${cc_name#"$CROSS"}" ;;
    esac
fi
make_args=(-C "$luajit_src" -j"$(nproc)")
if [ "$arch" = "x86" ]; then
    make_args+=("HOST_CC=$cc -m32" "CC=$cc -m32")
else
    make_args+=("HOST_CC=$host_cc" "CC=$luajit_cc")
fi
if [ -n "${CROSS:-}" ]; then
    make_args+=("CROSS=$CROSS")
fi
make "${make_args[@]}"
mkdir -p "$root/luajit"
luajit_lib="$(find "$luajit_src/src" -maxdepth 1 \( -type f -o -type l \) -name 'libluajit*.so*' | sort | head -n 1)"
if [ -z "$luajit_lib" ]; then
    echo "failed to find LuaJIT shared library" >&2
    exit 1
fi
cp -L "$luajit_lib" "$root/luajit/libluajit.so"

luau_src="$work/Luau"
fetch_git "$luau_src" "https://github.com/luau-lang/luau.git" "0.750"
luau_project="$work/luau-combined"
mkdir -p "$luau_project"
cat > "$luau_project/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.20)
project(luau_combined LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
file(TO_CMAKE_PATH "${LUAU_SOURCE}" LUAU_SOURCE)
file(GLOB VM_SOURCES "${LUAU_SOURCE}/VM/src/*.cpp")
file(GLOB COMPILER_SOURCES "${LUAU_SOURCE}/Compiler/src/*.cpp")
file(GLOB AST_SOURCES "${LUAU_SOURCE}/Ast/src/*.cpp")
file(GLOB BYTECODE_SOURCES "${LUAU_SOURCE}/Bytecode/src/*.cpp")
file(GLOB COMMON_SOURCES "${LUAU_SOURCE}/Common/src/*.cpp")
add_library(luau_combined SHARED
    ${VM_SOURCES}
    ${COMPILER_SOURCES}
    ${AST_SOURCES}
    ${BYTECODE_SOURCES}
    ${COMMON_SOURCES}
)
target_include_directories(luau_combined PRIVATE
    "${LUAU_SOURCE}/Common/include"
    "${LUAU_SOURCE}/VM/include"
    "${LUAU_SOURCE}/VM/src"
    "${LUAU_SOURCE}/Compiler/include"
    "${LUAU_SOURCE}/Compiler/src"
    "${LUAU_SOURCE}/Ast/include"
    "${LUAU_SOURCE}/Ast/src"
    "${LUAU_SOURCE}/Bytecode/include"
    "${LUAU_SOURCE}/Bytecode/src"
)
target_compile_definitions(luau_combined PRIVATE
    LUA_API=extern\"C\"
    LUACODE_API=extern\"C\"
    _CRT_SECURE_NO_WARNINGS
)
set_target_properties(luau_combined PROPERTIES OUTPUT_NAME "luau")
EOF
luau_flags=(
    "-DCMAKE_C_COMPILER=$cc"
    "-DCMAKE_CXX_COMPILER=$cxx"
)
if [ "$arch" = "x86" ]; then
    luau_flags+=(
        "-DCMAKE_C_FLAGS=-m32"
        "-DCMAKE_CXX_FLAGS=-m32"
        "-DCMAKE_EXE_LINKER_FLAGS=-m32"
        "-DCMAKE_SHARED_LINKER_FLAGS=-m32"
    )
fi
cmake -S "$luau_project" -B "$luau_project/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DLUAU_SOURCE="$luau_src" "${luau_flags[@]}"
cmake --build "$luau_project/build" --parallel
mkdir -p "$root/luau"
cp "$luau_project/build/libluau.so" "$root/luau/libluau.so"
