# Writes the files of docs/ into a C++ source as byte arrays, so the help pages
# are in the programs themselves and a build runs from wherever it is.
#   cmake -DOUT=<file.cpp> -DDOCS_DIR=<dir> -DFILES=<a|b|c> -P embed_docs.cmake
string(REPLACE "|" ";" files "${FILES}")
set(out "// Generated from docs/ by cmake/embed_docs.cmake. Do not edit.\n#include \"web/help.h\"\n\nnamespace hs {\nnamespace {\n")
set(table "")
set(i 0)
foreach(f ${files})
  file(READ "${DOCS_DIR}/${f}" hex HEX)
  string(REGEX REPLACE "(................................................................)" "\\1\n" hex "${hex}")
  string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," bytes "${hex}")
  string(APPEND out "const unsigned char doc_${i}[] = {\n${bytes}0};\n")
  string(APPEND table "    {\"${f}\", reinterpret_cast<const char*>(doc_${i}), sizeof doc_${i} - 1},\n")
  math(EXPR i "${i} + 1")
endforeach()
string(APPEND out "}  // namespace\n\nconst std::vector<EmbeddedDoc>& embedded_docs() {\n  static const std::vector<EmbeddedDoc> docs = {\n${table}  };\n  return docs;\n}\n\n}  // namespace hs\n")
file(WRITE "${OUT}" "${out}")
