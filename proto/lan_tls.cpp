#include <p2premote/lan_tls.h>
#include <p2premote/session_policy.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#include <wincrypt.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace p2premote {
namespace {

template<class T, auto Free> using Handle = std::unique_ptr<T, decltype(Free)>;
using Key = Handle<EVP_PKEY, EVP_PKEY_free>;
using Certificate = Handle<X509, X509_free>;
using Clock = std::chrono::steady_clock;

std::string Hex(const unsigned char* bytes, std::size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string text(size * 2, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        text[i * 2] = digits[bytes[i] >> 4];
        text[i * 2 + 1] = digits[bytes[i] & 15];
    }
    return text;
}

bool IsHex(std::string_view text) {
    return text.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

bool IsDeviceKey(EVP_PKEY* key) {
    char group[32]{};
    return key && EVP_PKEY_is_a(key, "EC") &&
        EVP_PKEY_get_utf8_string_param(key, OSSL_PKEY_PARAM_GROUP_NAME, group, sizeof(group), nullptr) == 1 &&
        (std::string_view(group) == "prime256v1" || std::string_view(group) == "P-256");
}

std::string KeyId(EVP_PKEY* key) {
    if (!IsDeviceKey(key)) return {};
    const int size = i2d_PUBKEY(key, nullptr);
    if (size <= 0 || size > 256) return {};
    std::string der(static_cast<std::size_t>(size), '\0');
    auto ptr = reinterpret_cast<unsigned char*>(der.data());
    return i2d_PUBKEY(key, &ptr) == size ? LanDigest(der) : std::string{};
}

std::string Protect(std::string_view data, bool encrypt) {
#if defined(_WIN32)
    DATA_BLOB input{static_cast<DWORD>(data.size()), reinterpret_cast<BYTE*>(const_cast<char*>(data.data()))};
    DATA_BLOB output{};
    const auto ok = encrypt
        ? CryptProtectData(&input, L"P2P Remote LAN device identity", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output)
        : CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &output);
    if (!ok) throw std::runtime_error("Could not protect or open the LAN device identity");
    const Handle<void, LocalFree> allocated(output.pbData, LocalFree);
    std::string bytes(reinterpret_cast<const char*>(output.pbData), output.cbData);
    SecureZeroMemory(output.pbData, output.cbData);
    return bytes;
#else
    (void)encrypt;
    return std::string(data);
#endif
}

struct Identity {
    Certificate certificate{nullptr, X509_free};
    Key key{nullptr, EVP_PKEY_free};
};

void AddCertificateExtension(X509* cert, int id, const char* value) {
    const Handle<X509_EXTENSION, X509_EXTENSION_free> extension(X509V3_EXT_conf_nid(nullptr, nullptr, id, value), X509_EXTENSION_free);
    if (!extension || X509_add_ext(cert, extension.get(), -1) != 1) {
        throw std::runtime_error("Could not set LAN certificate extension");
    }
}

Identity IssueIdentity(bool authority = false, const char* common_name = "P2P Remote LAN Device") {
    Identity identity;
    identity.key.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "prime256v1"));
    identity.certificate.reset(X509_new());
    const auto cert = identity.certificate.get();
    const auto key = identity.key.get();
    unsigned char serial[16]{};
    if (!key || !cert || RAND_bytes(serial, sizeof(serial)) != 1) throw std::runtime_error("Could not create LAN identity");
    serial[0] = (serial[0] & 0x7f) | 1;
    const Handle<BIGNUM, BN_free> number(BN_bin2bn(serial, sizeof(serial), nullptr), BN_free);
    auto* name = X509_get_subject_name(cert);
    if (!number || !name || !BN_to_ASN1_INTEGER(number.get(), X509_get_serialNumber(cert)) ||
        X509_set_version(cert, 2) != 1 || !X509_gmtime_adj(X509_getm_notBefore(cert), -86400) ||
        !X509_gmtime_adj(X509_getm_notAfter(cert), 10L * 365 * 86400) ||
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
            reinterpret_cast<const unsigned char*>(common_name), -1, -1, 0) != 1 ||
        X509_set_issuer_name(cert, name) != 1 || X509_set_pubkey(cert, key) != 1) {
        throw std::runtime_error("Could not encode LAN device identity");
    }
    if (authority) {
        AddCertificateExtension(cert, NID_basic_constraints, "critical,CA:TRUE,pathlen:0");
        AddCertificateExtension(cert, NID_key_usage, "critical,keyCertSign,cRLSign");
        const auto dotted = [](std::uint32_t value) {
            return std::to_string(value >> 24) + "." + std::to_string((value >> 16) & 255) + "." +
                std::to_string((value >> 8) & 255) + "." + std::to_string(value & 255);
        };
        std::string constraints = "critical,permitted;DNS:.p2premote.invalid";
        for (const auto& network : lan_browser_networks) {
            constraints += ",permitted;IP:" + dotted(network.prefix) + "/" + dotted(network.mask);
        }
        AddCertificateExtension(cert, NID_name_constraints, constraints.c_str());
    }
    if (X509_sign(cert, key, EVP_sha256()) <= 0) throw std::runtime_error("Could not sign LAN device identity");
    return identity;
}

Identity OpenIdentity(const std::filesystem::path& directory, bool authority = false) {
    std::filesystem::create_directories(directory);
    const auto file = directory / "identity.dat";
    if (!std::filesystem::exists(file)) {
        auto identity = IssueIdentity(authority, authority ? "P2P Remote LAN HTTPS CA" : "P2P Remote LAN Device");
        const Handle<BIO, BIO_free> buffer(BIO_new(BIO_s_mem()), BIO_free);
        if (!buffer || PEM_write_bio_X509(buffer.get(), identity.certificate.get()) != 1 ||
            PEM_write_bio_PrivateKey(buffer.get(), identity.key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
            throw std::runtime_error("Could not encode LAN device identity");
        }
        char* bytes{};
        const auto size = BIO_get_mem_data(buffer.get(), &bytes);
        const auto protected_data = Protect({bytes, static_cast<std::size_t>(size)}, true);
        OPENSSL_cleanse(bytes, static_cast<std::size_t>(size));
        if (WriteLanState(file, protected_data, false)) return identity;
        // Another viewer in this installation can win the first creation.
    }
    const auto disk = ReadLanState(file, 16384);
    if (disk.empty()) throw std::runtime_error("Could not read LAN device identity");
    auto pem = Protect(disk, false);
    const Handle<BIO, BIO_free> buffer(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
    Identity identity;
    if (buffer) {
        identity.certificate.reset(PEM_read_bio_X509(buffer.get(), nullptr, nullptr, nullptr));
        identity.key.reset(PEM_read_bio_PrivateKey(buffer.get(), nullptr, [](char*, int, int, void*) { return 0; }, nullptr));
    }
    OPENSSL_cleanse(pem.data(), pem.size());
    if (!identity.certificate || !IsDeviceKey(identity.key.get()) ||
        X509_check_private_key(identity.certificate.get(), identity.key.get()) != 1) {
        throw std::runtime_error("Invalid LAN device identity");
    }
    return identity;
}

std::shared_ptr<SSL_CTX> Context() {
    std::shared_ptr<SSL_CTX> ctx(SSL_CTX_new(TLS_method()), SSL_CTX_free);
    if (!ctx || SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION) != 1) {
        throw std::runtime_error("Could not initialize LAN TLS");
    }
    SSL_CTX_set_options(ctx.get(), SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_TICKET);
    SSL_CTX_set_session_cache_mode(ctx.get(), SSL_SESS_CACHE_OFF);
    SSL_CTX_set_num_tickets(ctx.get(), 0);
    return ctx;
}

bool WaitSocket(std::uintptr_t socket, bool writing, std::stop_token stop, Clock::time_point deadline) {
    while (!stop.stop_requested() && Clock::now() < deadline) {
#if defined(_WIN32)
        WSAPOLLFD wait{socket, static_cast<short>(writing ? POLLOUT : POLLIN), 0};
        const int result = WSAPoll(&wait, 1, 25);
#else
        pollfd wait{static_cast<int>(socket), static_cast<short>(writing ? POLLOUT : POLLIN), 0};
        const int result = poll(&wait, 1, 25);
        if (result < 0 && errno == EINTR) continue;
#endif
        if (result < 0) return false;
        if (result > 0) return (wait.revents & wait.events) != 0;
    }
    return false;
}

} // namespace

bool IsLanDeviceId(std::string_view id) noexcept { return id.size() == 64 && IsHex(id); }

std::string LanBrowserProofMessage(std::string_view nonce) {
    return "p2premote:lan-browser:v1\n" + std::string(nonce);
}

bool VerifyLanBrowserProof(std::string_view public_key, std::string_view nonce, std::string_view signature) {
    if (!IsLanDeviceId(public_key) || !IsLanDeviceId(nonce) || signature.size() != 128 || !IsHex(signature)) return false;
    const auto decode = [](std::string_view hex, unsigned char* bytes) {
        const auto nibble = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
        for (std::size_t i = 0; i < hex.size() / 2; ++i) {
            bytes[i] = static_cast<unsigned char>(16 * nibble(hex[2 * i]) + nibble(hex[2 * i + 1]));
        }
    };
    unsigned char key_bytes[32]{}, proof_bytes[64]{};
    decode(public_key, key_bytes);
    decode(signature, proof_bytes);
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(
        EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key_bytes, sizeof(key_bytes)), EVP_PKEY_free);
    const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> context(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const auto message = LanBrowserProofMessage(nonce);
    return key && context && EVP_DigestVerifyInit(context.get(), nullptr, nullptr, nullptr, key.get()) == 1 &&
        EVP_DigestVerify(context.get(), proof_bytes, sizeof(proof_bytes),
            reinterpret_cast<const unsigned char*>(message.data()), message.size()) == 1;
}

std::string LanRandomId() {
    unsigned char bytes[32]{};
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) throw std::runtime_error("Could not generate LAN challenge");
    return Hex(bytes, sizeof(bytes));
}

std::string LanDigest(std::string_view bytes) {
    unsigned char digest[32]{};
    if (EVP_Digest(bytes.data(), bytes.size(), digest, nullptr, EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("Could not hash LAN identity");
    }
    return Hex(digest, sizeof(digest));
}

std::string LanDeviceName(std::string_view name) {
    if (name.empty() || name.size() > 128 || std::ranges::any_of(name, [](unsigned char ch) { return ch < 32 || ch == 127; })) {
        return "P2P Remote";
    }
    return std::string(name);
}

std::string LanTlsContext::PublicKeyDer() const {
    auto* key = context_ ? SSL_CTX_get0_privatekey(context_.get()) : nullptr;
    const int size = key ? i2d_PUBKEY(key, nullptr) : 0;
    if (size <= 0 || size > 256) throw std::runtime_error("Could not encode device public key");
    std::string der(static_cast<std::size_t>(size), '\0');
    auto* data = reinterpret_cast<unsigned char*>(der.data());
    if (i2d_PUBKEY(key, &data) != size) throw std::runtime_error("Could not encode device public key");
    return der;
}

std::string LanTlsContext::SignSha256(std::string_view message) const {
    auto* key = context_ ? SSL_CTX_get0_privatekey(context_.get()) : nullptr;
    const Handle<EVP_MD_CTX, EVP_MD_CTX_free> md(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    const auto* bytes = reinterpret_cast<const unsigned char*>(message.data());
    std::size_t size{};
    if (!key || !md || EVP_DigestSignInit(md.get(), nullptr, EVP_sha256(), nullptr, key) != 1 ||
        EVP_DigestSign(md.get(), nullptr, &size, bytes, message.size()) != 1 || size == 0 || size > 256) {
        throw std::runtime_error("Could not sign device challenge");
    }
    std::string signature(size, '\0');
    if (EVP_DigestSign(md.get(), reinterpret_cast<unsigned char*>(signature.data()), &size, bytes, message.size()) != 1) {
        throw std::runtime_error("Could not sign device challenge");
    }
    signature.resize(size);
    return signature;
}

LanTlsContext LanTlsContext::Device(const std::filesystem::path& directory) {
    const auto identity = OpenIdentity(directory);
    LanTlsContext result;
    result.context_ = Context();
    result.id_ = KeyId(identity.key.get());
    if (result.id_.empty() || SSL_CTX_use_certificate(result.context_.get(), identity.certificate.get()) != 1 ||
        SSL_CTX_use_PrivateKey(result.context_.get(), identity.key.get()) != 1) {
        throw std::runtime_error("Could not configure LAN TLS device identity");
    }
    SSL_CTX_set_verify_depth(result.context_.get(), 0);
    SSL_CTX_set_verify(result.context_.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT,
        [](int valid, X509_STORE_CTX* check) {
            return valid || (X509_STORE_CTX_get_error_depth(check) == 0 &&
                X509_STORE_CTX_get_error(check) == X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT) ? 1 : 0;
        });
    return result;
}

LanTlsContext LanTlsContext::AccessCode(bool server) {
    LanTlsContext result;
    result.context_ = Context();
    if (server) {
        const auto identity = IssueIdentity();
        if (SSL_CTX_use_certificate(result.context_.get(), identity.certificate.get()) != 1 ||
            SSL_CTX_use_PrivateKey(result.context_.get(), identity.key.get()) != 1) {
            throw std::runtime_error("Could not configure LAN access-code TLS");
        }
    }
    // The access-code exchange authenticates the server certificate.
    return result;
}

LanTlsContext LanTlsContext::Browser(const std::filesystem::path& directory, std::span<const std::string> addresses) {
    const auto issuer = OpenIdentity(directory, true);
    const auto leaf = IssueIdentity(false, "P2P Remote LAN HTTPS");
    const auto cert = leaf.certificate.get();
    std::string names = "IP:127.0.0.1";
    for (const auto& address : addresses) {
        if (address == "127.0.0.1") continue;
        const Handle<ASN1_OCTET_STRING, ASN1_OCTET_STRING_free> parsed(a2i_IPADDRESS(address.c_str()), ASN1_OCTET_STRING_free);
        if (!parsed || ASN1_STRING_length(parsed.get()) != 4) continue;
        std::uint32_t ip{};
        for (int i = 0; i < 4; ++i) ip = (ip << 8) | ASN1_STRING_get0_data(parsed.get())[i];
        if (IsLanBrowserIpv4(ip)) names += ",IP:" + address;
    }
    AddCertificateExtension(cert, NID_basic_constraints, "critical,CA:FALSE");
    AddCertificateExtension(cert, NID_key_usage, "critical,digitalSignature");
    AddCertificateExtension(cert, NID_ext_key_usage, "serverAuth");
    AddCertificateExtension(cert, NID_subject_alt_name, names.c_str());
    LanTlsContext result;
    result.context_ = Context();
    const Handle<BIO, BIO_free> pem(BIO_new(BIO_s_mem()), BIO_free);
    if (!pem || X509_check_ca(issuer.certificate.get()) <= 0 ||
        !X509_gmtime_adj(X509_getm_notAfter(cert), 365L * 86400) ||
        X509_set_issuer_name(cert, X509_get_subject_name(issuer.certificate.get())) != 1 ||
        X509_sign(cert, issuer.key.get(), EVP_sha256()) <= 0 ||
        SSL_CTX_use_certificate(result.context_.get(), cert) != 1 ||
        SSL_CTX_use_PrivateKey(result.context_.get(), leaf.key.get()) != 1 ||
        PEM_write_bio_X509(pem.get(), issuer.certificate.get()) != 1) {
        throw std::runtime_error("Could not configure LAN HTTPS identity");
    }
    char* data{};
    const auto length = BIO_get_mem_data(pem.get(), &data);
    result.ca_pem_.assign(data, static_cast<std::size_t>(length));
    return result;
}

LanTlsSocket::LanTlsSocket(const LanTlsContext& context, std::uintptr_t socket) : socket_(socket), ssl_(SSL_new(context.context_.get())) {
    if (!ssl_ || SSL_set_fd(ssl_, static_cast<int>(socket)) != 1) {
        SSL_free(ssl_);
        throw std::runtime_error("Could not attach LAN TLS socket");
    }
}

LanTlsSocket::~LanTlsSocket() { SSL_free(ssl_); }

bool LanTlsSocket::Handshake(bool server, std::stop_token stop) {
    if (server) SSL_set_accept_state(ssl_);
    else SSL_set_connect_state(ssl_);
    const auto deadline = Clock::now() + std::chrono::seconds(4);
    while (!stop.stop_requested()) {
        ERR_clear_error();
        const auto result = SSL_do_handshake(ssl_);
        if (result == 1) return true;
        const auto error = SSL_get_error(ssl_, result);
        if ((error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) ||
            !WaitSocket(socket_, error == SSL_ERROR_WANT_WRITE, stop, deadline)) return false;
    }
    return false;
}

LanTlsSocket::AcceptStatus LanTlsSocket::AcceptStep() {
    ERR_clear_error();
    const auto result = SSL_accept(ssl_);
    if (result == 1) return AcceptStatus::established;
    const auto error = SSL_get_error(ssl_, result);
    return error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE ? AcceptStatus::pending : AcceptStatus::failed;
}

std::string LanTlsSocket::PeerId() const {
    const Certificate peer(SSL_get1_peer_certificate(ssl_), X509_free);
    if (!peer) return {};
    auto* key = X509_get0_pubkey(peer.get());
    if (!key || X509_verify(peer.get(), key) != 1 || X509_cmp_current_time(X509_get0_notBefore(peer.get())) >= 0 ||
        X509_cmp_current_time(X509_get0_notAfter(peer.get())) <= 0) return {};
    return KeyId(key);
}

std::string LanTlsSocket::ServerCertificateDigest(bool server) const {
    const auto* certificate = server ? SSL_get_certificate(ssl_) : SSL_get0_peer_certificate(ssl_);
    unsigned char digest[32]{};
    unsigned length{};
    if (!certificate || X509_digest(certificate, EVP_sha256(), digest, &length) != 1 || length != sizeof(digest)) return {};
    return Hex(digest, sizeof(digest));
}

std::string LanTlsSocket::PairingCode() const {
    unsigned char bytes[4]{};
    constexpr char label[] = "EXPORTER-P2PRemote-LAN-pairing-v2";
    if (SSL_export_keying_material(ssl_, bytes, sizeof(bytes), label, sizeof(label) - 1, nullptr, 0, 0) != 1) return {};
    std::uint32_t number = (std::uint32_t{bytes[0]} << 24) | (std::uint32_t{bytes[1]} << 16) |
        (std::uint32_t{bytes[2]} << 8) | std::uint32_t{bytes[3]};
    auto code = std::to_string(number % 1'000'000);
    return std::string(6 - code.size(), '0') + code;
}

int LanTlsSocket::Read(char* bytes, int length) {
    ERR_clear_error();
    const int result = SSL_read(ssl_, bytes, length);
    if (result > 0) return result;
    const auto error = SSL_get_error(ssl_, result);
    if (error == SSL_ERROR_WANT_READ || error == SSL_ERROR_WANT_WRITE) return -1;
    return error == SSL_ERROR_ZERO_RETURN ? 0 : -2;
}

bool LanTlsSocket::Write(std::string_view data, std::stop_token stop, unsigned timeout_ms) {
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!data.empty() && !stop.stop_requested()) {
        ERR_clear_error();
        const auto count = SSL_write(ssl_, data.data(), static_cast<int>(std::min(data.size(), std::size_t{INT_MAX})));
        if (count > 0) {
            data.remove_prefix(static_cast<std::size_t>(count));
            continue;
        }
        const auto error = SSL_get_error(ssl_, count);
        if ((error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) ||
            !WaitSocket(socket_, error == SSL_ERROR_WANT_WRITE, stop, deadline)) return false;
    }
    return data.empty();
}

void LanTlsSocket::Shutdown() noexcept { SSL_shutdown(ssl_); }

std::string ReadLanState(const std::filesystem::path& path, std::size_t limit) {
    std::string data(limit + 1, '\0');
#if defined(_WIN32)
    const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return {};
    FILE_ATTRIBUTE_TAG_INFO attributes{};
    DWORD count{};
    const bool ok = GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) &&
        !(attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
        ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &count, nullptr);
    CloseHandle(file);
    if (!ok || count > limit) return {};
#else
    const auto file = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (file < 0) return {};
    struct stat attributes{};
    const auto count = fstat(file, &attributes) == 0 && S_ISREG(attributes.st_mode) &&
        attributes.st_uid == geteuid() && (attributes.st_mode & 0077) == 0 ? read(file, data.data(), data.size()) : -1;
    close(file);
    if (count < 0 || static_cast<std::size_t>(count) > limit) return {};
#endif
    data.resize(static_cast<std::size_t>(count));
    return data;
}

bool WriteLanState(const std::filesystem::path& path, std::string_view bytes, bool replace) {
    // Keep the temporary name short even when the destination includes a long fingerprint.
    const auto temporary = path.parent_path() / (".tmp-" + LanRandomId().substr(0, 32));
#if defined(_WIN32)
    const auto file = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    DWORD written{};
    const bool saved = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
        written == bytes.size() && FlushFileBuffers(file);
    CloseHandle(file);
    const bool committed = saved && MoveFileExW(temporary.c_str(), path.c_str(),
        MOVEFILE_WRITE_THROUGH | (replace ? MOVEFILE_REPLACE_EXISTING : 0));
    if (!committed) DeleteFileW(temporary.c_str());
#else
    const auto file = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0) return false;
    while (!bytes.empty()) {
        const auto written = write(file, bytes.data(), bytes.size());
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) break;
        bytes.remove_prefix(static_cast<std::size_t>(written));
    }
    const bool saved = bytes.empty() && fsync(file) == 0;
    close(file);
    const bool committed = saved && (replace ? rename(temporary.c_str(), path.c_str()) : link(temporary.c_str(), path.c_str())) == 0;
    if (!committed || !replace) unlink(temporary.c_str());
#endif
    return committed;
}

} // namespace p2premote
