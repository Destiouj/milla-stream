# h264bsd built-in Baseline H.264 decoder (fallback when AVCDecLib is not installed).
set(H264BSD_DIR "${CMAKE_CURRENT_LIST_DIR}/h264bsd")

file(GLOB H264BSD_SOURCES CONFIGURE_DEPENDS "${H264BSD_DIR}/*.c")

add_library(rec_h264bsd STATIC ${H264BSD_SOURCES})
target_include_directories(rec_h264bsd PUBLIC "${H264BSD_DIR}")
target_compile_options(rec_h264bsd PRIVATE -O2 -w)
