// ANSI <-> UTF-8 conversion for the SCDP wire format.
//
// The game passes ANSI (CP_ACP) strings through the DirectPlay API, but the
// sidecar's wire format is UTF-8. Converting at this single codec point keeps
// accented player names intact in both directions: before this existed the raw
// CP1252 bytes went out as-is and the sidecar decoded them as UTF-8, so "Zoë"
// arrived as "Zo\u{FFFD}" and every such name collided in the roster (N-11).
//
// Kept in its own header so tests can compile the exact shipped code.
#pragma once

#include <windows.h>
#include <string>

namespace shcwire {

/// CP_ACP -> UTF-8. Returns the input unchanged when conversion is impossible,
/// so a malformed name can never be dropped on the floor.
inline std::string AnsiToUtf8(const std::string& s) {
    if (s.empty()) return s;
    int wlen = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
    if (wlen <= 0) return s;
    std::wstring w((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), &w[0], wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, w.data(), wlen, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return s;
    std::string out((size_t)ulen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), wlen, &out[0], ulen, nullptr, nullptr);
    return out;
}

/// UTF-8 -> CP_ACP. Input that is not valid UTF-8 is passed through unchanged
/// rather than mangled, so an old peer sending raw ANSI still interoperates.
/// MB_ERR_INVALID_CHARS is required for that: without it MultiByteToWideChar
/// silently substitutes U+FFFD and the call still reports success.
inline std::string Utf8ToAnsi(const std::string& s) {
    if (s.empty()) return s;
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
    if (wlen <= 0) return s;
    std::wstring w((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), &w[0], wlen);
    int alen = WideCharToMultiByte(CP_ACP, 0, w.data(), wlen, nullptr, 0, nullptr, nullptr);
    if (alen <= 0) return s;
    std::string out((size_t)alen, '\0');
    WideCharToMultiByte(CP_ACP, 0, w.data(), wlen, &out[0], alen, nullptr, nullptr);
    return out;
}

}  // namespace shcwire
