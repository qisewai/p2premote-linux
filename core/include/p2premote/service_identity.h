#pragma once

#include <string_view>

#if defined(_WIN32)
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Security.Cryptography.Certificates.h>
#endif

namespace p2premote {

inline constexpr wchar_t wuhan_service_address[] = L"https://111.170.34.243:8443";
struct BundledServiceIdentity {
    std::wstring_view host;
    int port;
    std::string_view public_key_pin;
    const char* ca_certificate;
};

inline constexpr BundledServiceIdentity bundled_service_identities[] = {
    {L"111.170.34.243", 8443, "sha256//2usEgxHqDFfik2rJRjTyfUbQVWdV64AxCzRfU34dVB4=", R"pem(-----BEGIN CERTIFICATE-----
MIIBsTCCAVigAwIBAgIUNvMOdraMOmYLrb5CL69Ej055gYowCgYIKoZIzj0EAwIw
JTEjMCEGA1UEAwwaUDJQUmVtb3RlIFd1aGFuIFByaXZhdGUgQ0EwHhcNMjYxMTIy
MTQzNTMyWhcNMzYxMTE5MTQzNTMyWjAlMSMwIQYDVQQDDBpQMlBSZW1vdGUgV3Vo
YW4gUHJpdmF0ZSBDQTBZMBMGByqGSM49AgEGCCqGSM49AwEHA0IABPHfGaJQjGLr
eOM2wHUzfeG5oGMOJUxdbqDwu72sCiyc6eJMPyiA6hsFsiCBfFOameKuPtvsE2kL
d/DrwbRuKEmjZjBkMB0GA1UdDgQWBBRcIbzmPdT7v5/U2GbaKVqqUc/EADAfBgNV
HSMEGDAWgBRcIbzmPdT7v5/U2GbaKVqqUc/EADASBgNVHRMBAf8ECDAGAQH/AgEA
MA4GA1UdDwEB/wQEAwIBBjAKBggqhkjOPQQDAgNHADBEAiApP9cFwXhG6iJwVlLL
wxS5CxfWc+KP+E4C87/LhMy34gIgRo8lpnUFX0+kc5BGVbJGctxjlgtUwnigwPW4
mAvduqw=
-----END CERTIFICATE-----
)pem"},
    {L"202.189.9.217", 58480, "sha256//Kvi6DnYCQl1TO8P3x9s9ImS1Fq5hQ3URaWeapYdgTvk=", R"pem(-----BEGIN CERTIFICATE-----
MIIBmzCCAUKgAwIBAgIJAMJkvP6qWWIYMAoGCCqGSM49BAMCMDAxLjAsBgNVBAMM
JVAyUCBSZW1vdGUgMjAyLjE4OS45LjIxNyBCb290c3RyYXAgQ0EwHhcNMjYxMjA3
MDQ1NzI2WhcNMjcwNjA1MDQ1NzI2WjAwMS4wLAYDVQQDDCVQMlAgUmVtb3RlIDIw
Mi4xODkuOS4yMTcgQm9vdHN0cmFwIENBMFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcD
QgAEpG8RjeA+ziPS9OeRql4qOWij1ir25gBMntCqaXXVh7BVh8ncpGd9fi0DohEG
85EWwQCtk2bTkrSYvkZ1EltU8KNFMEMwEgYDVR0TAQH/BAgwBgEB/wIBADAOBgNV
HQ8BAf8EBAMCAQYwHQYDVR0OBBYEFJTadoPfD05G4Xw5CaSGsdsqoCRuMAoGCCqG
SM49BAMCA0cAMEQCIHmOrwzYAUyiDXcBR11BnrbkycsADF8amSa/2A2Q0UFaAiAR
N8B7a3Jh1KshwzV+nnnRYlo9sJcHoxNKzho38Tp16Q==
-----END CERTIFICATE-----
)pem"},
};

inline constexpr const BundledServiceIdentity* FindBundledServiceIdentity(std::wstring_view host, int port) noexcept {
    for (const auto& identity : bundled_service_identities) {
        if (identity.host == host && identity.port == port) {
            return &identity;
        }
    }
    return nullptr;
}

#if defined(_WIN32)
const BundledServiceIdentity* FindBundledServiceIdentity(const winrt::Windows::Foundation::Uri& endpoint);
bool MatchesBundledServiceKey(
    const winrt::Windows::Security::Cryptography::Certificates::Certificate& certificate,
    const BundledServiceIdentity& identity) noexcept;
#endif

} // namespace p2premote
