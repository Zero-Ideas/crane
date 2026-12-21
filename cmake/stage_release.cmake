# Copies one build's files into releases/<os>/<cpu>/ and writes release.json beside them.
# -DFILES=a|b|c  -DDESTS=dir1|dir2  -DVERSION=x.y.z  -DOS=windows  -DARCH=x64
string(REPLACE "|" ";" files "${FILES}")
string(REPLACE "|" ";" dests "${DESTS}")
foreach(dest ${dests})
  # The folder is generated: anything left from an older build would be offered as part of this one.
  file(REMOVE_RECURSE "${dest}")
  file(MAKE_DIRECTORY "${dest}")
  set(entries "")
  foreach(f ${files})
    get_filename_component(name "${f}" NAME)
    file(COPY_FILE "${f}" "${dest}/${name}")
    file(SHA256 "${dest}/${name}" digest)
    file(SIZE "${dest}/${name}" length)
    if(entries)
      string(APPEND entries ",\n")
    endif()
    string(APPEND entries "    \"${name}\": {\"sha256\": \"${digest}\", \"length\": ${length}}")
  endforeach()
  file(WRITE "${dest}/release.json"
    "{\n  \"schema\": 1,\n  \"version\": \"${VERSION}\",\n  \"os\": \"${OS}\",\n  \"arch\": \"${ARCH}\",\n  \"files\": {\n${entries}\n  }\n}\n")
endforeach()
