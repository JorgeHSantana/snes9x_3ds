#include "doctest.h"
#include "msu1.h"
#include "fixtures.h"
#define DR_FLAC_NO_OGG
#include "vendor/dr_flac.h"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using fixtures::make_tmpdir;
using fixtures::put_file;
using fixtures::write_pcm_at;

// Fixtures generated with:
//   ffmpeg -f s16le -ar 44100 -ac 2 -i ramp.raw
//          -metadata MSU1_LOOPPOINT=500 ramp2000-loop500.flac   (one line)
// where ramp.raw holds 2000 frames of L=i, R=-i — the same pattern
// fixtures::write_pcm_at produces, so decode output can be byte-compared.
static const uint32_t kFrames = 2000;
static const uint32_t kLoop   = 500;

static bool copy_file(const char* src, const std::string& dst)
{
    FILE* in = fopen(src, "rb");
    if (!in) return false;
    FILE* out = fopen(dst.c_str(), "wb");
    if (!out) { fclose(in); return false; }
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) fwrite(buf, 1, n, out);
    fclose(in); fclose(out);
    return true;
}

static std::vector<uint8_t> expected_ramp(uint32_t firstFrame, uint32_t frameCount)
{
    std::vector<uint8_t> v(frameCount * MSU1_BYTES_PER_SAMPLE);
    for (uint32_t i = 0; i < frameCount; i++) {
        int16_t l = (int16_t)(firstFrame + i);
        int16_t r = (int16_t)-(int32_t)(firstFrame + i);
        memcpy(&v[i * 4 + 0], &l, 2);
        memcpy(&v[i * 4 + 2], &r, 2);
    }
    return v;
}

static std::string setup_game(std::string& dir)
{
    dir = make_tmpdir();
    REQUIRE_FALSE(dir.empty());
    std::string rom = put_file(dir, "Game.sfc", "", 0);
    REQUIRE_FALSE(rom.empty());
    put_file(dir, "Game.msu", "", 0);
    return rom;
}

TEST_CASE("flac fallback loads when the pcm is missing; loop from metadata tag")
{
    std::string dir;
    std::string rom = setup_game(dir);
    REQUIRE(copy_file("fixtures/ramp2000-loop500.flac", dir + "/Game-1.flac"));

    Msu1State st = {};
    REQUIRE(msu1_init(st, rom.c_str()) == Msu1Result::Ok);

    msu1_write_port(st, 4, 1);
    msu1_write_port(st, 5, 0);

    CHECK((st.status & MSU1_FLAG_AUDIO_ERROR) == 0);
    CHECK(st.audio_file == nullptr);
    CHECK(st.audio_flac != nullptr);
    CHECK(st.audio_size == kFrames * MSU1_BYTES_PER_SAMPLE);
    CHECK(st.audio_loop_point == kLoop);

    msu1_shutdown(st);
}

TEST_CASE("flac decode is byte-identical to the raw pcm it replaces")
{
    std::string dir;
    std::string rom = setup_game(dir);
    REQUIRE(copy_file("fixtures/ramp2000-loop500.flac", dir + "/Game-1.flac"));

    Msu1State st = {};
    REQUIRE(msu1_init(st, rom.c_str()) == Msu1Result::Ok);
    msu1_write_port(st, 4, 1);
    msu1_write_port(st, 5, 0);
    msu1_write_port(st, 7, 0x01);   // play, no repeat
    REQUIRE((st.status & MSU1_FLAG_AUDIO_PLAYING) != 0);

    std::vector<uint8_t> out(kFrames * MSU1_BYTES_PER_SAMPLE);
    uint32_t got = msu1_read_audio(st, out.data(), (uint32_t)out.size());
    CHECK(got == out.size());
    CHECK(out == expected_ramp(0, kFrames));

    // no repeat: track ends exactly at the last sample
    uint8_t extra[64];
    CHECK(msu1_read_audio(st, extra, sizeof(extra)) == 0);
    CHECK((st.status & MSU1_FLAG_AUDIO_PLAYING) == 0);

    msu1_shutdown(st);
}

TEST_CASE("flac loop wraps exactly at the tagged sample")
{
    std::string dir;
    std::string rom = setup_game(dir);
    REQUIRE(copy_file("fixtures/ramp2000-loop500.flac", dir + "/Game-1.flac"));

    Msu1State st = {};
    REQUIRE(msu1_init(st, rom.c_str()) == Msu1Result::Ok);
    msu1_write_port(st, 4, 1);
    msu1_write_port(st, 5, 0);
    msu1_write_port(st, 7, 0x03);   // play + repeat

    // drain the whole track, then 100 more frames past the wrap
    std::vector<uint8_t> out(kFrames * MSU1_BYTES_PER_SAMPLE);
    REQUIRE(msu1_read_audio(st, out.data(), (uint32_t)out.size()) == out.size());

    std::vector<uint8_t> wrapped(100 * MSU1_BYTES_PER_SAMPLE);
    uint32_t got = msu1_read_audio(st, wrapped.data(), (uint32_t)wrapped.size());
    CHECK(got == wrapped.size());
    CHECK(wrapped == expected_ramp(kLoop, 100));
    CHECK((st.status & MSU1_FLAG_AUDIO_PLAYING) != 0);

    msu1_shutdown(st);
}

TEST_CASE("flac without a loop tag loops from the start")
{
    std::string dir;
    std::string rom = setup_game(dir);
    REQUIRE(copy_file("fixtures/ramp2000-notag.flac", dir + "/Game-1.flac"));

    Msu1State st = {};
    REQUIRE(msu1_init(st, rom.c_str()) == Msu1Result::Ok);
    msu1_write_port(st, 4, 1);
    msu1_write_port(st, 5, 0);

    CHECK((st.status & MSU1_FLAG_AUDIO_ERROR) == 0);
    CHECK(st.audio_loop_point == 0);

    msu1_shutdown(st);
}

TEST_CASE("a raw pcm is preferred over a flac with the same number")
{
    std::string dir;
    std::string rom = setup_game(dir);
    REQUIRE(write_pcm_at((dir + "/Game-1.pcm").c_str(), 0, 32));
    REQUIRE(copy_file("fixtures/ramp2000-loop500.flac", dir + "/Game-1.flac"));

    Msu1State st = {};
    REQUIRE(msu1_init(st, rom.c_str()) == Msu1Result::Ok);
    msu1_write_port(st, 4, 1);
    msu1_write_port(st, 5, 0);

    CHECK(st.audio_file != nullptr);
    CHECK(st.audio_flac == nullptr);
    CHECK(st.audio_size == 32 * MSU1_BYTES_PER_SAMPLE);

    msu1_shutdown(st);
}

TEST_CASE("msu1_detect works when the pack's ROM is a .zip (issue #29)")
{
    std::string dir = make_tmpdir();
    REQUIRE_FALSE(dir.empty());
    // the zip's basename is what matters: FileLoader sets ROMFilename to the
    // zip path, and msu1 strips the last extension to find "<base>.msu"
    std::string rom = put_file(dir, "Game.zip", "PK", 2);
    REQUIRE_FALSE(rom.empty());
    put_file(dir, "Game.msu", "", 0);

    CHECK(msu1_detect(rom.c_str()));

    Msu1State st = {};
    CHECK(msu1_init(st, rom.c_str()) == Msu1Result::Ok);
    msu1_shutdown(st);
}

TEST_CASE("msu1_build_track_path_ext formats <base>-<N><ext>")
{
    char out[64];
    REQUIRE(msu1_build_track_path_ext("/roms/Game", 7, ".flac", out, sizeof(out)));
    CHECK(strcmp(out, "/roms/Game-7.flac") == 0);
}

// Jorge's console, 2026-12-31: back from a save with the track 69 s in,
// the music took 30 s to start. His FLACs have no seek table, so dr_flac
// seeks by bisecting the file, and each probe starts at an arbitrary byte
// and scans for the next frame. Compressed audio holds byte pairs that look
// like a frame's sync code; one whose header bits named another sample
// size ended the scan for good (before the header's own CRC was looked
// at), the bisection gave up, and the seek fell back to reading the track
// from its first byte: 7.7 MB at the Old 3DS's pace. Such a header is now
// skipped like any other false sync.
TEST_CASE("flac: a false sync code naming another sample size is skipped, not the end of the stream")
{
    FILE* in = fopen("fixtures/ramp2000-notag.flac", "rb");
    REQUIRE(in != nullptr);
    std::vector<uint8_t> file(64 * 1024);
    file.resize(fread(file.data(), 1, file.size(), in));
    fclose(in);
    REQUIRE(file.size() > 8);
    REQUIRE(memcmp(file.data(), "fLaC", 4) == 0);
    // walk the metadata blocks to the first audio frame
    size_t at = 4;
    for (;;) {
        REQUIRE(at + 4 <= file.size());
        const bool last = (file[at] & 0x80) != 0;
        const size_t len = ((size_t)file[at + 1] << 16) | ((size_t)file[at + 2] << 8) | file[at + 3];
        at += 4 + len;
        if (last) break;
    }
    REQUIRE(at < file.size());
    // sync code, block size 4096 and 44.1 kHz, then channels and a sample
    // size of 8 bits where the stream says 16, then frame number 0
    static const uint8_t falseSync[] = { 0xFF, 0xF8, 0xC9, 0x12, 0x00 };
    std::vector<uint8_t> stream(file.begin(), file.begin() + (long)at);
    stream.insert(stream.end(), falseSync, falseSync + sizeof(falseSync));
    stream.insert(stream.end(), file.begin() + (long)at, file.end());

    drflac* fl = drflac_open_memory(stream.data(), stream.size(), nullptr);
    REQUIRE(fl != nullptr);
    std::vector<int16_t> pcm(kFrames * 2);
    const drflac_uint64 got = drflac_read_pcm_frames_s16(fl, kFrames, pcm.data());
    drflac_close(fl);
    REQUIRE(got == kFrames);
    const std::vector<uint8_t> want = expected_ramp(0, kFrames);
    CHECK(memcmp(pcm.data(), want.data(), want.size()) == 0);
}

