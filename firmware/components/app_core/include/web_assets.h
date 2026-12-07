/**
 * @file web_assets.h
 * @brief 内置网页的 gzip 字节流（由 tools/build_web.py 生成）。
 */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** web/index.html 经 gzip -9 压缩后的字节；服务端直接带 Content-Encoding: gzip 返回。 */
extern const uint8_t web_index_gz[];
extern const unsigned int web_index_gz_len;

#ifdef __cplusplus
}
#endif
