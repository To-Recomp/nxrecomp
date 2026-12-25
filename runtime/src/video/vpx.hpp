// libvpx, loaded at run time (dlopen / LoadLibrary): no build or link dependency, and without the library NVDEC submissions
// are still accepted but not decoded. The API declarations are libvpx's own public headers (third_party/vpx).
#pragma once
#include "vpx/vpx_decoder.h"
#include "vpx/vp8dx.h"

namespace nxrt {

struct VpxApi {
    bool ok = false;
    vpx_codec_iface_t* (*vp9_dx)() = nullptr;
    vpx_codec_err_t (*dec_init_ver)(vpx_codec_ctx_t*, vpx_codec_iface_t*, const vpx_codec_dec_cfg_t*, vpx_codec_flags_t, int) = nullptr;
    vpx_codec_err_t (*decode)(vpx_codec_ctx_t*, const uint8_t*, unsigned int, void*, long) = nullptr;
    vpx_image_t* (*get_frame)(vpx_codec_ctx_t*, vpx_codec_iter_t*) = nullptr;
    vpx_codec_err_t (*destroy)(vpx_codec_ctx_t*) = nullptr;
    const char* (*error_detail)(const vpx_codec_ctx_t*) = nullptr;
    vpx_codec_err_t (*control)(vpx_codec_ctx_t*, int, ...) = nullptr;
};
const VpxApi& vpx_api();

} // namespace nxrt
