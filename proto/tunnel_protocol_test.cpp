#include <p2premote/tunnel_protocol.h>

#include <iostream>
#include <string>

using namespace p2premote;

int main() {
    bool passed = true;
    const auto check = [&](bool condition, const char* name) {
        if (!condition) std::cerr << name << '\n';
        passed &= condition;
    };

    // 1. OPEN round-trip and validation
    const auto open_wire = EncodeTunnelOpen(7, 22, 0x01, "127.0.0.1");
    check(open_wire.has_value(), "Failed to encode OPEN");
    const auto open_frame = open_wire ? DecodeTunnelFrame(*open_wire) : std::nullopt;
    check(open_frame && open_frame->type == TunnelMessageType::open && open_frame->stream_id == 7,
        "Decoded OPEN header mismatch");
    const auto open_payload = open_frame ? DecodeTunnelOpen(open_frame->payload) : std::nullopt;
    check(open_payload && open_payload->remote_port == 22 && open_payload->flags == 0x01 &&
        open_payload->target_host == "127.0.0.1", "Decoded OPEN payload mismatch");

    check(!EncodeTunnelOpen(7, 0, 0, "127.0.0.1"), "Accepted zero remote port");
    check(!EncodeTunnelOpen(0, 22, 0, "127.0.0.1"), "Accepted zero stream_id");
    check(!EncodeTunnelOpen(7, 22, 0, std::string(256, 'a')), "Accepted overlong target host");

    // 2. OPEN_OK and OPEN_ERR round-trip
    const auto ok_wire = EncodeTunnelOpenOk(9, tunnel_initial_window);
    const auto ok_frame = ok_wire ? DecodeTunnelFrame(*ok_wire) : std::nullopt;
    const auto ok_win = ok_frame ? DecodeTunnelOpenOk(ok_frame->payload) : std::nullopt;
    check(ok_win && *ok_win == tunnel_initial_window, "OPEN_OK window mismatch");
    check(!EncodeTunnelOpenOk(9, 0), "Accepted zero initial window");

    const auto err_wire = EncodeTunnelOpenErr(9, TunnelErrorCode::forbidden, "target denied");
    const auto err_frame = err_wire ? DecodeTunnelFrame(*err_wire) : std::nullopt;
    const auto err_payload = err_frame ? DecodeTunnelOpenErr(err_frame->payload) : std::nullopt;
    check(err_payload && err_payload->code == TunnelErrorCode::forbidden &&
        err_payload->detail == "target denied", "OPEN_ERR mismatch");

    // 3. DATA, WINDOW, FIN, RST
    const std::string binary_chunk("\x00\x01\xffssh-ready", 12);
    const auto data_wire = EncodeTunnelFrame(TunnelMessageType::data, 13, binary_chunk);
    const auto data_frame = data_wire ? DecodeTunnelFrame(*data_wire) : std::nullopt;
    check(data_frame && data_frame->type == TunnelMessageType::data && data_frame->stream_id == 13 &&
        data_frame->payload == binary_chunk, "DATA binary payload mismatch");

    const std::string max_chunk(tunnel_max_payload, 'z');
    const auto max_wire = EncodeTunnelFrame(TunnelMessageType::data, 1, max_chunk);
    check(max_wire && max_wire->size() == tunnel_frame_limit &&
        DecodeTunnelFrame(*max_wire)->payload == max_chunk, "Max tunnel frame failed");
    check(!EncodeTunnelFrame(TunnelMessageType::data, 1, max_chunk + 'x'), "Accepted frame over limit");

    const auto win_wire = EncodeTunnelWindow(13, 65536);
    const auto win_frame = win_wire ? DecodeTunnelFrame(*win_wire) : std::nullopt;
    const auto win_val = win_frame ? DecodeTunnelWindow(win_frame->payload) : std::nullopt;
    check(win_val && *win_val == 65536, "WINDOW mismatch");
    check(!EncodeTunnelWindow(13, 0), "Accepted zero WINDOW");

    const auto fin_wire = EncodeTunnelFrame(TunnelMessageType::fin, 13);
    const auto rst_wire = EncodeTunnelFrame(TunnelMessageType::rst, 13);
    check(fin_wire && DecodeTunnelFrame(*fin_wire)->type == TunnelMessageType::fin, "FIN failed");
    check(rst_wire && DecodeTunnelFrame(*rst_wire)->type == TunnelMessageType::rst, "RST failed");
    check(!EncodeTunnelFrame(TunnelMessageType::fin, 13, "x"), "FIN allowed non-empty payload");

    // 4. Malformed header rejection
    if (fin_wire) {
        check(!DecodeTunnelFrame(fin_wire->substr(0, fin_wire->size() - 1)), "Accepted truncated frame");
        check(!DecodeTunnelFrame(*fin_wire + 'x'), "Accepted trailing byte");
        for (std::size_t idx : {0, 1, 2, 3, 4, 8}) {
            auto bad = *fin_wire;
            bad[idx] = static_cast<char>(bad[idx] ^ 0x55);
            if (idx == 4) {
                // Make stream_id == 0
                bad[4] = bad[5] = bad[6] = bad[7] = 0;
            }
            check(!DecodeTunnelFrame(bad), "Accepted malformed frame header");
        }
    }

    check(NormalizeTunnelTarget("") == "127.0.0.1" && NormalizeTunnelTarget("LocalHost") == "127.0.0.1",
        "Legacy default target changed");
    check(NormalizeTunnelTarget("192.0.2.7") == "192.0.2.7" && NormalizeTunnelTarget("::1") == "::1",
        "Explicit IP target changed");

    return passed ? 0 : 1;
}
