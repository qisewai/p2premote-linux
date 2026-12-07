#include "host_session.h"
#include "cloud_host.h"
#include "desktop_audio.h"
#include "service_support.h"
#include <p2premote/lan_device.h>
#include <p2premote/session_policy.h>
#include "backend_factory.h"
#include "virtual_desktop.h"
#if P2PREMOTE_LINUX_HOST_KMS
#include "kms_desktop_session.h"
#endif

#include <charconv>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <unistd.h>

namespace {

std::atomic_bool g_stop{false};

void OnSignal(int) noexcept {
    g_stop.store(true, std::memory_order_release);
}

std::string DefaultHostname() {
    char buf[256]{};
    if (gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') {
        return std::string(buf);
    }
    return "Linux Host";
}

void PrintUsage(const char* argv0) {
    std::cerr << "Usage: " << argv0
              << " --code <6-64 chars> [--port 27887] [--fps " << p2premote::linux_host::kDefaultHostFps
              << "] [--max-height 1080] [--name <hostname>] [--backend=auto|x11|wayland|kms|virtual|x11-virtual|wayland-virtual] [--probe]\n"
              << "  Independent desktop profiles: --virtual-desktop=auto|ubuntu|ukui|xfce|plasma\n"
              << "  Environment fallback: P2PREMOTE_ACCESS_CODE\n";
}

int ParseNumber(std::string_view text) {
    int number{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() ? number : -1;
}

} // namespace

int main(int argc, char** argv) {
    using namespace p2premote::linux_host;

#if P2PREMOTE_LINUX_HOST_KMS
    if (argc == 2 && std::string_view(argv[1]) == "--wake-kms-display") return RunKmsDisplayWake();
#endif
    if (argc == 2 && std::string_view(argv[1]) == "--capture-desktop-audio") return RunDesktopAudioCapture();
    if (argc == 2 && std::string_view(argv[1]) == "--enable-port-forward") return SetServicePortForward(true);
    if (argc == 2 && std::string_view(argv[1]) == "--disable-port-forward") return SetServicePortForward(false);
    if (argc == 2 && std::string_view(argv[1]) == "--enable-hardware-encoding") return SetServiceHardwareEncoding(true);
    if (argc == 2 && std::string_view(argv[1]) == "--disable-hardware-encoding") return SetServiceHardwareEncoding(false);
    if (argc == 2 && std::string_view(argv[1]) == "--set-connection-code") return ManageConnectionCode();
    if (argc == 2 && std::string_view(argv[1]) == "--enable-service") return ManageHostService(true);
    if (argc == 2 && std::string_view(argv[1]) == "--disable-service") return ManageHostService(false);
    if (argc == 2 && std::string_view(argv[1]) == "--enable-cloud-service") {
        return ManageCloudHostService(true, ValidCloudHostConfig);
    }
    if (argc == 2 && std::string_view(argv[1]) == "--disable-cloud-service") {
        return ManageCloudHostService(false, ValidCloudHostConfig);
    }
    if (argc == 2 && std::string_view(argv[1]) == "--enable-machine-service") {
        return ManageMachineHostService(true, ValidMachineHostConfig);
    }
    if (argc == 2 && std::string_view(argv[1]) == "--disable-machine-service") {
        return ManageMachineHostService(false, ValidMachineHostConfig);
    }
    if (argc == 2 && std::string_view(argv[1]) == "--enable-unattended") return SetUnattended(true);
    if (argc == 2 && std::string_view(argv[1]) == "--disable-unattended") return SetUnattended(false);
    if (argc == 2 && std::string_view(argv[1]) == "--install-host-service") {
        return InstallHostServices(ValidCloudHostConfig);
    }
    if (argc == 2 && std::string_view(argv[1]) == "--uninstall-host-service") {
        return UninstallHostServices();
    }
    if (argc == 4 && std::string_view(argv[1]) == "--apply-update") {
        return ApplyLinuxSystemUpdate(argv[2], argv[3]);
    }
    if (argc == 3 && std::string_view(argv[1]) == "--apply-downloaded-update") {
        return ApplyDownloadedLinuxUpdate(argv[2]);
    }

    HostConfig cfg;
    bool system_service = false;
    bool probe = false;
    bool virtual_control = false;
    std::string_view virtual_profile = "auto";
    cfg.display_name = DefaultHostname();
    if (const char* env_code = std::getenv("P2PREMOTE_ACCESS_CODE"); env_code && *env_code) {
        cfg.access_code = env_code;
    }

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto next_val = [&](std::string& out) -> bool {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        if (arg == "--probe") {
            probe = true;
        } else if (arg.starts_with("--backend=")) {
            const auto backend = ParseBackend(std::string_view(arg).substr(10));
            if (!backend) { PrintUsage(argv[0]); return 2; }
            cfg.backend = *backend;
        } else if (arg.starts_with("--virtual-desktop=")) {
            virtual_profile = std::string_view(argv[i]).substr(std::string_view("--virtual-desktop=").size());
            if (virtual_profile != "auto" && virtual_profile != "ubuntu" && virtual_profile != "ukui" &&
                virtual_profile != "xfce" && virtual_profile != "plasma") {
                PrintUsage(argv[0]);
                return 2;
            }
        } else if (arg == "--virtual-desktop-control") {
            virtual_control = true;
        } else if (arg == "--system-service") {
            system_service = true;
        } else if (arg == "--code") {
            if (!next_val(cfg.access_code)) { PrintUsage(argv[0]); return 2; }
        } else if (arg == "--name") {
            if (!next_val(cfg.display_name)) { PrintUsage(argv[0]); return 2; }
        } else if (arg == "--port") {
            std::string v;
            if (!next_val(v)) { PrintUsage(argv[0]); return 2; }
            const int parsed = ParseNumber(v);
            if (parsed <= 0 || parsed > 65535) { PrintUsage(argv[0]); return 2; }
            cfg.port = static_cast<std::uint16_t>(parsed);
        } else if (arg == "--fps") {
            std::string v;
            if (!next_val(v)) { PrintUsage(argv[0]); return 2; }
            const int parsed = ParseNumber(v);
            if (parsed < 5 || parsed > 60) { PrintUsage(argv[0]); return 2; }
            cfg.fps = static_cast<unsigned>(parsed);
        } else if (arg == "--max-height") {
            std::string v;
            if (!next_val(v)) { PrintUsage(argv[0]); return 2; }
            const int parsed = ParseNumber(v);
            if (parsed < 360 || parsed > 2160) { PrintUsage(argv[0]); return 2; }
            cfg.max_height = parsed;
        } else if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            PrintUsage(argv[0]);
            return 2;
        }
    }

    if (!IsVirtualBackend(cfg.backend) && (virtual_profile != "auto" || virtual_control)) {
        std::cerr << "Error: Independent desktop options require --backend=virtual, x11-virtual or wayland-virtual.\n";
        return 2;
    }

    if (probe) {
        const auto capabilities = ProbeDesktop(cfg.backend, virtual_profile);
        std::cout << std::boolalpha << "{\"backend\":\"" << BackendName(capabilities.backend)
                  << "\",\"built\":" << capabilities.built
                  << ",\"xorg_active\":" << capabilities.xorg_active
                  << ",\"uinput_writable\":" << capabilities.uinput_writable
                  << ",\"wayland_active\":" << capabilities.wayland_active
                  << ",\"unlocked\":" << capabilities.unlocked
                  << ",\"portal_available\":" << capabilities.portal_available
                  << ",\"kms_available\":" << capabilities.kms_available
                  << ",\"reason\":\"" << capabilities.reason << "\"}\n";
        return 0;
    }
    if (system_service) {
        if (cfg.backend == BackendPreference::wayland || IsVirtualBackend(cfg.backend)) {
            std::cerr << "Error: " << BackendName(cfg.backend) << " must run as a user process.\n";
            return 2;
        }
        return RunSystemService(argc, argv, std::move(cfg));
    }
    if (!p2premote::ValidLanAccessCode(cfg.access_code)) {
        std::cerr << "Error: --code (or P2PREMOTE_ACCESS_CODE) must be 6 to 64 characters.\n";
        PrintUsage(argv[0]);
        return 2;
    }

    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
    std::signal(SIGPIPE, SIG_IGN);

    cfg.backend = ResolveBackend(cfg.backend);
    char temp_logs[] = "/tmp/p2premote-minirtc.XXXXXX";
    if (mkdtemp(temp_logs)) cfg.log_dir = temp_logs;
    else {
        std::cerr << "Error: could not create a private MiniRTC log directory.\n";
        return 1;
    }

    if (IsVirtualBackend(cfg.backend)) {
        return RunVirtualDesktop(argc, argv, std::move(cfg), virtual_profile, virtual_control);
    }
    try {
        if (const auto* state = std::getenv("XDG_STATE_HOME"); state && *state && std::filesystem::path(state).is_absolute()) {
            cfg.lan_host_id = p2premote::LoadLanHostId(std::filesystem::path(state) / "p2premote");
        } else if (const auto* home = std::getenv("HOME"); home && *home) {
            cfg.lan_host_id = p2premote::LoadLanHostId(std::filesystem::path(home) / ".local/state/p2premote");
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    auto desktop = CreateDesktopSession(cfg.backend, cfg.fps);
    if (!desktop) {
        std::cerr << "Error: could not open the " << BackendName(cfg.backend) << " desktop backend\n";
        return 1;
    }

    auto session = std::make_unique<LinuxHostSession>(cfg, std::move(desktop));
    if (!session->Valid()) {
        std::cerr << "Error: failed to initialize Linux host session.\n";
        return 1;
    }

    std::cout << "[host] P2P Remote Linux Host running (backend=" << BackendName(cfg.backend) << ", fps="
              << cfg.fps << ", max_height=" << cfg.max_height << ")\n" << std::flush;

    while (!g_stop.load(std::memory_order_acquire)) {
        if (session->DesktopRevoked()) {
            std::cerr << "[host] Desktop sharing ended (" << BackendName(cfg.backend) << ")\n";
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    std::cout << "[host] shutting down...\n" << std::flush;
    return 0;
}
