#pragma once

// name, module-local id, API19 A32 word arity, concrete operation
#define OGPLAY_ZLIB_EXPORTS(X)                                                                                         \
    X("adler32", 0, 3, F_adler32)                                                                                      \
    X("adler32_combine", 1, 3, F_adler32_combine)                                                                      \
    X("adler32_combine64", 2, 3, F_adler32_combine64)                                                                  \
    X("compress", 3, 4, F_compress)                                                                                    \
    X("compress2", 4, 5, F_compress2)                                                                                  \
    X("compressBound", 5, 1, F_compressBound)                                                                          \
    X("crc32", 6, 3, F_crc32)                                                                                          \
    X("crc32_combine", 7, 3, F_crc32_combine)                                                                          \
    X("crc32_combine64", 8, 3, F_crc32_combine64)                                                                      \
    X("get_crc_table", 9, 0, F_get_crc_table)                                                                          \
    X("deflate", 10, 2, F_deflate)                                                                                     \
    X("deflateInit_", 11, 4, F_deflateInit_)                                                                           \
    X("deflateInit2_", 12, 8, F_deflateInit2_)                                                                         \
    X("deflateEnd", 13, 1, F_deflateEnd)                                                                               \
    X("deflateSetDictionary", 14, 3, F_deflateSetDictionary)                                                           \
    X("deflateResetKeep", 15, 1, F_deflateResetKeep)                                                                   \
    X("deflateReset", 16, 1, F_deflateReset)                                                                           \
    X("deflateSetHeader", 17, 2, F_deflateSetHeader)                                                                   \
    X("deflatePending", 18, 3, F_deflatePending)                                                                       \
    X("deflatePrime", 19, 3, F_deflatePrime)                                                                           \
    X("deflateTune", 20, 5, F_deflateTune)                                                                             \
    X("deflateBound", 21, 2, F_deflateBound)                                                                           \
    X("deflateParams", 22, 3, F_deflateParams)                                                                         \
    X("deflateCopy", 23, 2, F_deflateCopy)                                                                             \
    X("inflate", 24, 2, F_inflate)                                                                                     \
    X("inflateInit_", 25, 3, F_inflateInit_)                                                                           \
    X("inflateInit2_", 26, 4, F_inflateInit2_)                                                                         \
    X("inflateEnd", 27, 1, F_inflateEnd)                                                                               \
    X("inflateResetKeep", 28, 1, F_inflateResetKeep)                                                                   \
    X("inflateReset", 29, 1, F_inflateReset)                                                                           \
    X("inflateReset2", 30, 2, F_inflateReset2)                                                                         \
    X("inflatePrime", 31, 3, F_inflatePrime)                                                                           \
    X("inflateGetDictionary", 32, 3, F_inflateGetDictionary)                                                           \
    X("inflateSetDictionary", 33, 3, F_inflateSetDictionary)                                                           \
    X("inflateGetHeader", 34, 2, F_inflateGetHeader)                                                                   \
    X("inflateSync", 35, 1, F_inflateSync)                                                                             \
    X("inflateSyncPoint", 36, 1, F_inflateSyncPoint)                                                                   \
    X("inflateCopy", 37, 2, F_inflateCopy)                                                                             \
    X("inflateUndermine", 38, 2, F_inflateUndermine)                                                                   \
    X("inflateMark", 39, 1, F_inflateMark)                                                                             \
    X("inflateBack", 40, 5, F_inflateBack)                                                                             \
    X("inflateBackInit_", 41, 5, F_inflateBackInit_)                                                                   \
    X("inflateBackEnd", 42, 1, F_inflateBackEnd)                                                                       \
    X("uncompress", 43, 4, F_uncompress)                                                                               \
    X("zlibVersion", 44, 0, F_zlibVersion)                                                                             \
    X("zlibCompileFlags", 45, 0, F_zlibCompileFlags)                                                                   \
    X("zError", 46, 1, F_zError)                                                                                       \
    X("zcalloc", 47, 3, F_zcalloc)                                                                                     \
    X("zcfree", 48, 2, F_zcfree)                                                                                       \
    X("gzopen", 49, 2, F_gzopen)                                                                                       \
    X("gzopen64", 50, 2, F_gzopen64)                                                                                   \
    X("gzdopen", 51, 2, F_gzdopen)                                                                                     \
    X("gzbuffer", 52, 2, F_gzbuffer)                                                                                   \
    X("gzrewind", 53, 1, F_gzrewind)                                                                                   \
    X("gzseek", 54, 3, F_gzseek)                                                                                       \
    X("gzseek64", 55, 3, F_gzseek64)                                                                                   \
    X("gztell", 56, 1, F_gztell)                                                                                       \
    X("gztell64", 57, 1, F_gztell64)                                                                                   \
    X("gzoffset", 58, 1, F_gzoffset)                                                                                   \
    X("gzoffset64", 59, 1, F_gzoffset64)                                                                               \
    X("gzeof", 60, 1, F_gzeof)                                                                                         \
    X("gzerror", 61, 2, F_gzerror)                                                                                     \
    X("gzclearerr", 62, 1, F_gzclearerr)                                                                               \
    X("gzread", 63, 3, F_gzread)                                                                                       \
    X("gzgetc", 64, 1, F_gzgetc)                                                                                       \
    X("gzgetc_", 65, 1, F_gzgetc_)                                                                                     \
    X("gzungetc", 66, 2, F_gzungetc)                                                                                   \
    X("gzgets", 67, 3, F_gzgets)                                                                                       \
    X("gzdirect", 68, 1, F_gzdirect)                                                                                   \
    X("gzwrite", 69, 3, F_gzwrite)                                                                                     \
    X("gzputc", 70, 2, F_gzputc)                                                                                       \
    X("gzputs", 71, 2, F_gzputs)                                                                                       \
    X("gzvprintf", 72, 3, F_gzvprintf)                                                                                 \
    X("gzprintf", 73, 2, F_gzprintf)                                                                                   \
    X("gzflush", 74, 2, F_gzflush)                                                                                     \
    X("gzsetparams", 75, 3, F_gzsetparams)                                                                             \
    X("gzclose", 76, 1, F_gzclose)                                                                                     \
    X("gzclose_r", 77, 1, F_gzclose_r)                                                                                 \
    X("gzclose_w", 78, 1, F_gzclose_w)

namespace ogplay::runtime::zlib_boundary {
enum class Operation {
#define OGPLAY_ZLIB_OP(name, id, count, op) op,
    OGPLAY_ZLIB_EXPORTS(OGPLAY_ZLIB_OP)
#undef OGPLAY_ZLIB_OP
};
}  // namespace ogplay::runtime::zlib_boundary
