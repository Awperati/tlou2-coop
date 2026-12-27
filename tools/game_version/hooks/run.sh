#!/bin/bash
# Build and test the hook installer. TLOU2_EXE_FOLDER = folder with the version folders. Results in out/.
# With PYTHON set to a Python that has Capstone, a second decoder checks every moved instruction.
cd "$(dirname "$0")"; mkdir -p out; S=../../../src; Z=../../../third_party/zydis; C="${CC:-clang}"; X="${CXX:-clang++}"
D="-DZYDIS_STATIC_BUILD -DZYCORE_STATIC_BUILD"; F="-std=c++20 -Wall -Wextra $D -isystem $Z -I$S"; SRC="test_hook.cpp $S/hook/hook.cpp $S/version/resolver.cpp"
[ out/zydis.o -nt $Z/Zydis.c ] || "$C" -O1 $D -I$Z -c $Z/Zydis.c -o out/zydis.o || exit 1
"$X" $F -O2 $SRC out/zydis.o -o out/test_hook & a=$!; "$X" $F -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined $SRC out/zydis.o -o out/test_hook_san & b=$!
wait $a || exit 1; wait $b || exit 1
bad=0; out/test_hook || bad=1; echo "== same with memory checks"; out/test_hook_san > out/sanitizer.txt 2>&1 || bad=1; tail -1 out/sanitizer.txt
if [ -n "$TLOU2_EXE_FOLDER" ]; then
  one(){ local r=0   # NAME EXE
    out/test_hook $S/version/rules.txt "$2" targets.txt "out/moves-$1" > "out/$1.txt" 2>&1 || r=1
    [ -z "$PYTHON" ] || "$PYTHON" verify_moves.py "$2" "out/moves-$1" >> "out/$1.txt" 2>&1 || r=1; return $r; }
  p=(); names=(); for v in 1.0.10402.1014 1.0.10407.714 1.4.10515.636 1.6; do n=0
    while read -r e; do n=$((n+1)); names+=("$v-file$n"); one "$v-file$n" "$e" & p+=($!); done < <(find "$TLOU2_EXE_FOLDER/$v" -name tlou-ii.exe | sort); [ $n -gt 0 ] || echo "NOT TESTED: no tlou-ii.exe for $v"; done
  for j in ${p[@]}; do wait $j || bad=1; done; for v in "${names[@]}"; do echo "== $v"; cat out/$v.txt; done
else echo "TLOU2_EXE_FOLDER not set: game exes NOT checked"; fi
[ -n "$PYTHON" ] || echo "PYTHON not set: second decoder NOT run"
[ $bad = 0 ] && echo "ALL PASSED" || echo "SOMETHING FAILED"; exit $bad
