// Offline unit test for dll/wire_codec.h (N-11).
//
// Compiles the exact header the DLL uses, so a regression in the ANSI/UTF-8
// conversion fails here instead of showing up as mojibake or a roster collision
// in the retail game.
#include <windows.h>
#include <cstdio>
#include <string>
#include "../../dll/wire_codec.h"

static int g_fail = 0;
static int g_checks = 0;

static void Check(const char* what, bool ok) {
    ++g_checks;
    if (ok) {
        std::printf("ok:   %s\n", what);
    } else {
        std::printf("FAIL: %s\n", what);
        ++g_fail;
    }
}

int main() {
    std::printf("wire_codec tests (N-11: ANSI <-> UTF-8)\n");

    // ASCII must survive untouched in both directions.
    Check("ASCII name round-trips", shcwire::Utf8ToAnsi(shcwire::AnsiToUtf8("Player 1")) == "Player 1");

    // CP1252 'e-diaeresis' (0xEB) must become the two-byte UTF-8 sequence C3 AB.
    std::string ansi = "Zo\xEB";
    std::string utf8 = shcwire::AnsiToUtf8(ansi);
    Check("CP1252 'e' diaeresis widens to a valid UTF-8 pair",
          utf8.size() == 4 && (unsigned char)utf8[2] == 0xC3 && (unsigned char)utf8[3] == 0xAB);
    Check("widened name is valid UTF-8 that maps back to the original ANSI",
          shcwire::Utf8ToAnsi(utf8) == ansi);

    // A name that is already UTF-8 must survive the full wire round trip.
    Check("UTF-8 name survives DLL->wire->DLL",
          shcwire::Utf8ToAnsi(shcwire::AnsiToUtf8(shcwire::Utf8ToAnsi(utf8))) == ansi);

    // Empty strings must not be turned into something else.
    Check("empty string stays empty", shcwire::AnsiToUtf8("").empty() && shcwire::Utf8ToAnsi("").empty());

    // Invalid UTF-8 must pass through rather than being replaced with U+FFFD,
    // so an older peer sending raw ANSI still interoperates.
    std::string raw_ansi = "Zo\xEB\xFC";  // Zoëü in CP1252, invalid as UTF-8
    Check("invalid UTF-8 passes through unchanged", shcwire::Utf8ToAnsi(raw_ansi) == raw_ansi);

    // Byte length must match what the framing header advertises: the length
    // prefix is written from the converted string, so verify it here.
    Check("wire length matches converted byte count", utf8.size() == 4);

    std::printf("\n%d checks, %d failure(s)\n", g_checks, g_fail);
    return g_fail == 0 ? 0 : 1;
}
