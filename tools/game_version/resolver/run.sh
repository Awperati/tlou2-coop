#!/bin/bash
# Build and test. TLOU2_EXE_FOLDER = folder with the version folders. Every tlou-ii.exe in a version folder is tested, also in its subfolders. Never writes outside this folder.
cd "$(dirname "$0")"; : "${TLOU2_EXE_FOLDER:?set TLOU2_EXE_FOLDER}"; mkdir -p out; rm -f out/*.txt; S=../../../src
"${CXX:-clang++}" -std=c++20 -O2 -Wall -Wextra -I$S $S/version/resolver.cpp main.cpp -o out/resolver_test & a=$!
"${CXX:-clang++}" -std=c++20 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -I$S $S/version/resolver.cpp main.cpp -o out/resolver_san & b=$!
wait $a || exit 1; wait $b || exit 1
first(){ find "$TLOU2_EXE_FOLDER/$1" -name tlou-ii.exe | sort | head -1; }
t(){ "out/$1" $S/version/rules.txt $S/version/table.txt "$2" "$3" > "out/$4.txt" 2>&1; echo "exit $?" >> "out/$4.txt"; }
V=1.0.10402.1014; names=()
for x in "1.0 $V" "10407 1.0.10407.714" "1.4 1.4.10515.636" "1.6 1.6"; do set -- $x; n=0
  while read -r e; do n=$((n+1)); names+=("$1-file$n"); t resolver_test "$e" reference-$1.txt $1-file$n & done < <(find "$TLOU2_EXE_FOLDER/$2" -name tlou-ii.exe | sort)
  [ $n -gt 0 ] || echo "NOT TESTED: no tlou-ii.exe for $1"
done; wait
t resolver_test "$(first $V)" --selftest selftest & t resolver_san "$(first 1.6)" reference-1.6.txt sanitizer & t resolver_san "$(first $V)" --selftest sanitizer-selftest & wait
bad=0
for x in "${names[@]}" selftest sanitizer sanitizer-selftest; do echo "== $x"; grep -E 'resolved in|against|WRONG|not usable|no reference|PASS|FAIL|selftest|OFF|the mod would|weak:|usable|MOVED|cannot|ERROR|runtime error|exit' "out/$x.txt"; grep -q '^exit 0$' "out/$x.txt" || bad=1; done
[ $bad = 0 ] && echo "ALL PASSED" || echo "SOMETHING FAILED"; exit $bad
