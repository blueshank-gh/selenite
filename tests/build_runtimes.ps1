param(
    [ValidateSet("x64", "x86")]
    [string]$Arch = "x64",
    [string]$Root = ""
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"

if (-not $Root) {
    $Root = Join-Path (Get-Location) "test-runtimes"
}
$rootPath = [System.IO.Path]::GetFullPath($Root)
New-Item -ItemType Directory -Path $rootPath -Force | Out-Null

$tempBase = $env:RUNNER_TEMP
if (-not $tempBase) {
    $tempBase = [System.IO.Path]::GetTempPath()
}
$work = Join-Path $tempBase "selenite-runtimes-$Arch"
New-Item -ItemType Directory -Path $work -Force | Out-Null

function Download-File {
    param([string]$Url, [string]$Destination)
    if (Test-Path -LiteralPath $Destination) {
        return
    }
    Invoke-WebRequest -Uri $Url -OutFile $Destination -UseBasicParsing
}

function Resolve-MsvcWrapper {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    if (-not (Test-Path -LiteralPath $vswhere)) {
        throw "vswhere.exe was not found"
    }
    $vsPath = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vsPath) {
        throw "Visual Studio C++ tools were not found"
    }
    $vcvars = Join-Path $vsPath "VC\Auxiliary\Build\vcvarsall.bat"
    if (-not (Test-Path -LiteralPath $vcvars)) {
        throw "vcvarsall.bat was not found"
    }
    $archName = if ($Arch -eq "x86") { "x86" } else { "x64" }
    $wrapper = Join-Path $work "runtimes-msvc-$Arch.cmd"
    $content = "@echo off`r`ncall `"$vcvars`" $archName || exit /b 1`r`n%*`r`n"
    Set-Content -LiteralPath $wrapper -Value $content -Encoding ascii
    return $wrapper
}

function Invoke-Msvc {
    param([string]$Wrapper, [string]$Command)
    & cmd.exe /d /c "call `"$Wrapper`" $Command"
    if ($LASTEXITCODE -ne 0) {
        throw "command failed: $Command"
    }
}

$msvc = Resolve-MsvcWrapper

$luaVersions = @(
    @{ Version = "5.1.5"; Name = "lua51" },
    @{ Version = "5.2.4"; Name = "lua52" },
    @{ Version = "5.3.6"; Name = "lua53" },
    @{ Version = "5.4.7"; Name = "lua54" },
    @{ Version = "5.5.1"; Name = "lua55" }
)

foreach ($entry in $luaVersions) {
    $version = $entry.Version
    $name = $entry.Name
    $dirName = "lua-$version"
    $dir = Join-Path $rootPath $dirName
    New-Item -ItemType Directory -Path $dir -Force | Out-Null
    $archive = Join-Path $work "$dirName.tar.gz"
    Download-File "https://www.lua.org/ftp/$dirName.tar.gz" $archive
    $src = Join-Path $work $dirName
    if (-not (Test-Path -LiteralPath (Join-Path $src "src"))) {
        & tar.exe -xzf $archive -C $work
        if ($LASTEXITCODE -ne 0) {
            throw "failed to extract $archive"
        }
    }
    $output = Join-Path $dir "$name.dll"
    $implib = Join-Path $dir "$name.lib"
    $sources = Get-ChildItem -LiteralPath (Join-Path $src "src") -Filter "*.c" |
        Where-Object { $_.Name -notin @("lua.c", "luac.c", "print.c") } |
        Sort-Object Name |
        ForEach-Object { $_.FullName }
    $rsp = Join-Path $work "$name.rsp"
    $lines = @(
        "/nologo",
        "/O2",
        "/LD",
        "/MT",
        "/DLUA_BUILD_AS_DLL",
        "/I`"$(Join-Path $src 'src')`"",
        "/Fe:`"$output`"",
        "/link",
        "/IMPLIB:`"$implib`""
    )
    foreach ($source in $sources) {
        $lines += "`"$source`""
    }
    Set-Content -LiteralPath $rsp -Value $lines -Encoding ascii
    Invoke-Msvc $msvc "cl @`"$rsp`""
    if (-not (Test-Path -LiteralPath $output)) {
        throw "failed to build $output"
    }
}

$luajitSrc = Join-Path $work "LuaJIT"
if (-not (Test-Path -LiteralPath (Join-Path $luajitSrc "src"))) {
    $commit = "b82d612fe6d4d9901e63cb9fb9d7ddd201b03180"
    if ($env:LUAJIT_COMMIT) {
        $commit = $env:LUAJIT_COMMIT
    }
    & git init -q $luajitSrc
    if ($LASTEXITCODE -ne 0) { throw "git init failed for LuaJIT" }
    & git -C $luajitSrc remote add origin https://github.com/LuaJIT/LuaJIT.git
    if ($LASTEXITCODE -ne 0) { throw "git remote failed for LuaJIT" }
    & git -C $luajitSrc fetch -q --depth 1 origin $commit
    if ($LASTEXITCODE -ne 0) { throw "git fetch failed for LuaJIT" }
    & git -C $luajitSrc checkout -q --detach FETCH_HEAD
    if ($LASTEXITCODE -ne 0) { throw "git checkout failed for LuaJIT" }
}
Push-Location (Join-Path $luajitSrc "src")
try {
    Invoke-Msvc $msvc "msvcbuild.bat"
} finally {
    Pop-Location
}
$luajitDir = Join-Path $rootPath "luajit"
New-Item -ItemType Directory -Path $luajitDir -Force | Out-Null
$luajitDll = Join-Path $luajitSrc "src\lua51.dll"
if (-not (Test-Path -LiteralPath $luajitDll)) {
    throw "failed to build $luajitDll"
}
Copy-Item -LiteralPath $luajitDll -Destination (Join-Path $luajitDir "lua51.dll") -Force

$luauSrc = Join-Path $work "Luau"
if (-not (Test-Path -LiteralPath (Join-Path $luauSrc "VM\include\lua.h"))) {
    & git init -q $luauSrc
    if ($LASTEXITCODE -ne 0) { throw "git init failed for Luau" }
    & git -C $luauSrc remote add origin https://github.com/luau-lang/luau.git
    if ($LASTEXITCODE -ne 0) { throw "git remote failed for Luau" }
    & git -C $luauSrc fetch -q --depth 1 origin 0.750
    if ($LASTEXITCODE -ne 0) { throw "git fetch failed for Luau" }
    & git -C $luauSrc checkout -q --detach FETCH_HEAD
    if ($LASTEXITCODE -ne 0) { throw "git checkout failed for Luau" }
}
$luauProject = Join-Path $work "luau-combined"
New-Item -ItemType Directory -Path $luauProject -Force | Out-Null
$cmakeLists = @'
cmake_minimum_required(VERSION 3.20)
project(luau_combined LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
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
set_target_properties(luau_combined PROPERTIES
    OUTPUT_NAME "Luau"
    WINDOWS_EXPORT_ALL_SYMBOLS ON
)
'@
Set-Content -LiteralPath (Join-Path $luauProject "CMakeLists.txt") -Value $cmakeLists -Encoding ascii
$luauBuild = Join-Path $luauProject "build"
if (Test-Path -LiteralPath $luauBuild) {
    Remove-Item -LiteralPath $luauBuild -Recurse -Force
}
Invoke-Msvc $msvc "cmake -S `"$luauProject`" -B `"$luauBuild`" -G Ninja -DCMAKE_BUILD_TYPE=Release -DLUAU_SOURCE=`"$luauSrc`""
Invoke-Msvc $msvc "cmake --build `"$luauBuild`" --parallel"
$luauDir = Join-Path $rootPath "luau"
New-Item -ItemType Directory -Path $luauDir -Force | Out-Null
$luauDll = Join-Path $luauBuild "Luau.dll"
if (-not (Test-Path -LiteralPath $luauDll)) {
    throw "failed to build $luauDll"
}
Copy-Item -LiteralPath $luauDll -Destination (Join-Path $luauDir "Luau.dll") -Force
