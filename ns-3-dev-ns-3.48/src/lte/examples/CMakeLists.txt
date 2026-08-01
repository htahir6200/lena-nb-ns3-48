# Auto-generated for LENA-NB on ns-3.48
set(base_examples
    lena-nb-5G-scenario
    lena-simple
    lena-simple-epc
)

foreach(
  example
  ${base_examples}
)
  build_lib_example(
    NAME ${example}
    SOURCE_FILES ${example}.cc
    LIBRARIES_TO_LINK ${liblte}
                      ${libconfig-store}
  )
endforeach()
