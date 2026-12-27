#!/bin/bash
# Build the memory reader and the debugger: for Linux always, for Windows if clang-cl, the MSVC libraries and the Windows SDK are set (same variables as for the mod).
cd "$(dirname "$0")"; mkdir -p out; Z="-DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD"; ZY=../../../third_party/zydis; S=../../../src
"${CXX:-clang++}" -std=c++20 -O2 -Wall -Wextra memread.cpp -o out/memread || exit 1
[ out/zydis.o -nt $ZY/Zydis.c ] || "${CC:-clang}" -O1 $Z -I$ZY -c $ZY/Zydis.c -o out/zydis.o || exit 1
"${CXX:-clang++}" -std=c++20 -O2 -Wall -Wextra $Z -isystem $ZY -I$S trace.cpp out/zydis.o -o out/trace || exit 1
if [ -n "$TLOU2_LLVM_BIN" ] && [ -n "$TLOU2_VCTOOLS_DIR" ] && [ -n "$TLOU2_WINSDK_DIR" ]; then
  I=$(ls -d "$TLOU2_WINSDK_DIR"/Include/* | tail -1); L=$(ls -d "$TLOU2_WINSDK_DIR"/Lib/* | tail -1); V="$TLOU2_VCTOOLS_DIR"; lib(){ [ -d "$1/x64" ] && echo "$1/x64" || echo "$1/x86_64"; }
  C(){ "$TLOU2_LLVM_BIN/clang-cl" --target=x86_64-pc-windows-msvc /nologo /O2 /MT /imsvc "$V/include" /imsvc "$I/ucrt" /imsvc "$I/um" /imsvc "$I/shared" "$@"; }
  LINK=(-fuse-ld=lld /link /libpath:"$(lib "$V/lib")" /libpath:"$(lib "$L/ucrt")" /libpath:"$(lib "$L/um")")
  C /std:c++20 /EHsc /W4 memread.cpp /Foout/memread.obj /Feout/memread.exe "${LINK[@]}" || exit 1
  [ out/zydis.obj -nt $ZY/Zydis.c ] || C $Z /I$ZY /c $ZY/Zydis.c /Foout/zydis.obj || exit 1
  C /std:c++20 /EHsc /W4 $Z /imsvc $ZY /I$S /D_CRT_SECURE_NO_WARNINGS trace.cpp /Foout/trace.obj /Feout/trace.exe "${LINK[@]}" out/zydis.obj || exit 1
  echo "built memread, trace, memread.exe and trace.exe in out/"
else echo "built out/memread and out/trace; memread.exe and trace.exe NOT built: TLOU2_LLVM_BIN, TLOU2_VCTOOLS_DIR or TLOU2_WINSDK_DIR not set"; fi
