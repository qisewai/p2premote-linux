#pragma once

#include "media_codec.h"

struct ID3D11Device;

namespace minirtc {

std::unique_ptr<MediaCodec> CreateWindowsNvencEncoder(std::shared_ptr<SystemClock> clock,
    ID3D11Device* device, const MediaCodecConfig& config);

} // namespace minirtc
