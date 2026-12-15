#ifndef REC_OPUS_CONFIG_H
#define REC_OPUS_CONFIG_H

#define OPUS_BUILD 1
#define FIXED_POINT 1
#define DISABLE_FLOAT_API 1
#define NONTHREADSAFE_PSEUDOSTACK 1
#define PACKAGE_VERSION "1.5.2"

#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1

#if defined(__GNUC__) || defined(__clang__)
#define OPUS_RESTRICT __restrict__
#else
#define OPUS_RESTRICT
#endif

#endif
