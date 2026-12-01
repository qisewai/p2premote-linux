#include "x11_desktop_session.h"
#include "uinput_injector.h"

namespace p2premote::linux_host {

X11DesktopSession::X11DesktopSession() : input_(std::make_unique<UinputInjector>()) {}

X11DesktopSession::X11DesktopSession(ActiveXorgTarget target, std::unique_ptr<InputSink> input)
    : capture_(std::move(target)), input_(std::move(input)), console_(false) {}

bool X11DesktopSession::Start() {
    return console_ || capture_.GrabFrame().has_value();
}

void X11DesktopSession::Stop() noexcept {
    input_->ReleaseAll();
    capture_.Disconnect();
}

bool X11DesktopSession::WaitForActivity(std::chrono::microseconds timeout, std::stop_token stop) {
    // XShm is sampled at the caller's cadence. The stop token wakes shutdown.
    std::unique_lock lock(wait_mutex_);
    return timer_.wait_for(lock, stop, timeout, [] { return false; });
}

DesktopSessionState X11DesktopSession::State() const {
    return capture_.HasPublishedTarget() ? DesktopSessionState::ready : DesktopSessionState::waiting_desktop;
}

DesktopCapabilities X11DesktopSession::Capabilities() const {
    return {true, input_->IsAvailable(), false, console_};
}

} // namespace p2premote::linux_host
