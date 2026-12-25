#include "MediaCoreCommon.h"
#include <mutex>

namespace {
std::once_flag g_initOnce;

void ensureInitialized() noexcept {
    std::call_once(g_initOnce, []() noexcept {
        av_log_set_level(AV_LOG_QUIET);
    });
}
} // namespace

extern "C" {

REWIND_MEDIA_API int32_t rewind_media_version(void) {
    ensureInitialized();
    return REWIND_MEDIA_ABI_VERSION;
}

REWIND_MEDIA_API int32_t rewind_media_ffmpeg_versions(
    uint32_t* out_avutil,
    uint32_t* out_avcodec,
    uint32_t* out_avformat,
    uint32_t* out_swresample,
    uint32_t* out_swscale) {
    ensureInitialized();
    if (out_avutil) *out_avutil = ::avutil_version();
    if (out_avcodec) *out_avcodec = ::avcodec_version();
    if (out_avformat) *out_avformat = ::avformat_version();
    if (out_swresample) *out_swresample = ::swresample_version();
    if (out_swscale) *out_swscale = ::swscale_version();
    return REWIND_MEDIA_OK;
}

} // extern "C"
