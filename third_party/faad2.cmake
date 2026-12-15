# FAAD2 (libfaad) fixed-point AAC-LC / HE-AAC decoder — pure C, zero QuickTime.
set(FAAD2_DIR "${CMAKE_CURRENT_LIST_DIR}/faad2")

set(FAAD2_SOURCES
    "${FAAD2_DIR}/libfaad/bits.c"
    "${FAAD2_DIR}/libfaad/cfft.c"
    "${FAAD2_DIR}/libfaad/common.c"
    "${FAAD2_DIR}/libfaad/decoder.c"
    "${FAAD2_DIR}/libfaad/drc.c"
    "${FAAD2_DIR}/libfaad/error.c"
    "${FAAD2_DIR}/libfaad/filtbank.c"
    "${FAAD2_DIR}/libfaad/hcr.c"
    "${FAAD2_DIR}/libfaad/huffman.c"
    "${FAAD2_DIR}/libfaad/ic_predict.c"
    "${FAAD2_DIR}/libfaad/is.c"
    "${FAAD2_DIR}/libfaad/lt_predict.c"
    "${FAAD2_DIR}/libfaad/mdct.c"
    "${FAAD2_DIR}/libfaad/mp4.c"
    "${FAAD2_DIR}/libfaad/ms.c"
    "${FAAD2_DIR}/libfaad/output.c"
    "${FAAD2_DIR}/libfaad/pns.c"
    "${FAAD2_DIR}/libfaad/ps_dec.c"
    "${FAAD2_DIR}/libfaad/ps_syntax.c"
    "${FAAD2_DIR}/libfaad/pulse.c"
    "${FAAD2_DIR}/libfaad/rvlc.c"
    "${FAAD2_DIR}/libfaad/sbr_dct.c"
    "${FAAD2_DIR}/libfaad/sbr_dec.c"
    "${FAAD2_DIR}/libfaad/sbr_e_nf.c"
    "${FAAD2_DIR}/libfaad/sbr_fbt.c"
    "${FAAD2_DIR}/libfaad/sbr_hfadj.c"
    "${FAAD2_DIR}/libfaad/sbr_hfgen.c"
    "${FAAD2_DIR}/libfaad/sbr_huff.c"
    "${FAAD2_DIR}/libfaad/sbr_qmf.c"
    "${FAAD2_DIR}/libfaad/sbr_syntax.c"
    "${FAAD2_DIR}/libfaad/sbr_tf_grid.c"
    "${FAAD2_DIR}/libfaad/specrec.c"
    "${FAAD2_DIR}/libfaad/syntax.c"
    "${FAAD2_DIR}/libfaad/tns.c"
)

add_library(rec_faad2 STATIC ${FAAD2_SOURCES})
target_include_directories(rec_faad2 PUBLIC "${FAAD2_DIR}/include" PRIVATE "${FAAD2_DIR}/libfaad")
target_compile_definitions(rec_faad2 PRIVATE
    FIXED_POINT=1
    HAVE_STDINT_H=1
    HAVE_INTTYPES_H=1
    HAVE_STRING_H=1
    HAVE_STRINGS_H=1
    HAVE_MEMORY_H=1
    STDC_HEADERS=1
    PACKAGE_VERSION="2.11"
    FAAD2_VERSION="2.11"
)
target_compile_options(rec_faad2 PRIVATE -O2 -w)
