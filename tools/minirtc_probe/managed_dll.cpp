#include "managed_api.h"

#include "minirtc_inner.h"
#include "native_video_frame.h"

namespace {

using p2premote::native_minirtc::SendSignal;

int InitExternal(PeerPtr* peer, SendSignal send, void* context) {
    if (!peer || !send) return -1;
    return peer->peer_connection->Init(peer->pc_params, [=](const std::string& message) {
        send(message.data(), message.size(), context);
    });
}

int ReceiveExternal(PeerPtr* peer, const char* data, size_t size) {
    if (!peer || !data || !size || size > 64 * 1024) return -1;
    return peer->peer_connection->ReceiveExternalSignal(std::string(data, size));
}

int SendDesktopRefresh(PeerPtr* peer, const MiniRtcVideoFrame* frame, const char* stream_id) {
    if (!peer || !peer->peer_connection || !stream_id || !minirtc::IsValidVideoFrameInput(frame)) return -1;
    return peer->peer_connection->SendVideoFrame(frame, stream_id, true);
}

} // namespace

extern "C"
#ifdef _WIN32
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
const p2premote::native_minirtc::Api* P2PRemoteMiniRtcApi(unsigned version) {
    using namespace p2premote::native_minirtc;
    static const Api api{abi_version, &CreatePeer, &DestroyPeer, &AddVideoStream, &AddDataStream,
        &InitExternal, &ReceiveExternal, &JoinConnection, &SendVideoFrame, &SendDataFrame,
        &SendReliableDataFrame, &UpdateVideoBitrateLimit};
    static const DesktopRefreshApi desktop_refresh{api, &SendDesktopRefresh};
    if (version == desktop_refresh_api_version) return &desktop_refresh;
    return version == abi_version ? &api : nullptr;
}
