# Fixed-point libopus 1.5.2 decoder for Mac OS 9 & host tests.
file(GLOB REC_OPUS_SOURCES CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_LIST_DIR}/opus/celt/*.c
    ${CMAKE_CURRENT_LIST_DIR}/opus/silk/*.c
    ${CMAKE_CURRENT_LIST_DIR}/opus/silk/fixed/*.c
    ${CMAKE_CURRENT_LIST_DIR}/opus/src/*.c
)

add_library(rec_opus STATIC ${REC_OPUS_SOURCES})
target_include_directories(rec_opus PUBLIC
    ${CMAKE_CURRENT_LIST_DIR}/opus/include
)
target_include_directories(rec_opus PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/opus_cfg
    ${CMAKE_CURRENT_LIST_DIR}/opus/celt
    ${CMAKE_CURRENT_LIST_DIR}/opus/silk
    ${CMAKE_CURRENT_LIST_DIR}/opus/silk/fixed
    ${CMAKE_CURRENT_LIST_DIR}/opus/src
)
target_compile_definitions(rec_opus PRIVATE HAVE_CONFIG_H=1)
target_compile_options(rec_opus PRIVATE -O2 -Wno-sign-compare -Wno-unused-function -Wno-unused-but-set-variable)
