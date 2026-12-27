# Writes rules.txt and table.txt as byte arrays.
file(WRITE ${OUT}.tmp "#include <cstddef>\n")
foreach(n Rules Table)
    string(TOLOWER ${n} f)
    file(READ ${DIR}/${f}.txt hex HEX)
    string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," hex "${hex}")
    file(APPEND ${OUT}.tmp "extern const unsigned char k${n}Text[] = {${hex}};\nextern const size_t k${n}Size = sizeof(k${n}Text);\n")
endforeach()
file(RENAME ${OUT}.tmp ${OUT})
