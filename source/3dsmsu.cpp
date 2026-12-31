#include "3dsmsu.h"
#include "3dsmsuring.h"
#include "msu_flow.h"
#include <atomic>
#include <cstring>
#ifdef __3DS__
#include <3ds.h>   // svcGetSystemTick, for ra_ticks below
#endif

#define DR_FLAC_NO_OGG
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#include "vendor/dr_flac.h"
#pragma GCC diagnostic pop

namespace {
// host tests have no svcGetSystemTick; a zero clock just mutes timing logs.
// The Makefile defines __3DS__: this read _3DS until 2026-12-31, so the
// console ran on the zero clock too, every "ms" in the read-ahead lines
// was 0 and the lines that wait for time to pass never came
#ifdef __3DS__
inline uint64_t ra_ticks(void) { return svcGetSystemTick(); }
#else
inline uint64_t ra_ticks(void) { return 0; }
#endif
constexpr uint32_t RA_TICKS_PER_MS = 268123u;

struct BridgeState {
    bool             initialized;
    Msu1AudioBackend backend;
    int16_t*         staging;
    uint32_t         staging_samples;
    float            global_volume;
    float            user_volume;
    // mute/drain flags: written by the emu/main thread (msu3dsOnEvent),
    // read by the mixing thread (msu3dsFillAudio) — atomic per coding
    // standard section 7, matching snd3DS.generateSilence
    std::atomic<bool> menu_muted;
    std::atomic<bool> turbo_muted;
    std::atomic<bool> apt_muted;
    std::atomic<bool> drain_active;
    bool             queued_since_clear;   // mixing-thread-only (set in fill, cleared under drain)
    uint32_t         underruns;
    MsuFlow          flow;                 // mixing-thread-only (msu_flow.h)
};
BridgeState g_bridge = {};

// mixing thread, SNES lock held: one line when what the channel is fed
// changes and stays changed
void flow_note(int state)
{
    int was = MSU_FLOW_NONE;
    unsigned long long heldMs = 0;
    if (!msu_flow_note(&g_bridge.flow, state, ra_ticks() / RA_TICKS_PER_MS, &was, &heldMs)) { return; }
    msu1_diag("audio flow: %s for %u ms, now %s (track %u pos %u status=%02X volume=%u)",
              msu_flow_name(was), (unsigned)heldMs, msu_flow_name(state),
              (unsigned)MSU1.current_track, (unsigned)MSU1.audio_play_pos,
              (unsigned)MSU1.status, (unsigned)MSU1.volume);
}

// atomics make BridgeState non-copyable: reset member-wise instead of {}-assign
void reset_bridge(void)
{
    g_bridge.initialized        = false;
    g_bridge.backend            = Msu1AudioBackend{};
    g_bridge.staging            = nullptr;
    g_bridge.staging_samples    = 0;
    g_bridge.global_volume      = 0.0f;
    g_bridge.user_volume        = 0.0f;
    g_bridge.menu_muted         = false;
    g_bridge.turbo_muted        = false;
    g_bridge.apt_muted          = false;
    g_bridge.drain_active       = false;
    g_bridge.queued_since_clear = false;
    g_bridge.underruns          = 0;
    g_bridge.flow               = MsuFlow{};
}

void bridge_volume_cb(void) { msu3dsOnEvent(Msu1Event::VolumeChanged); }

void apply_mix(void)
{
    if (!g_bridge.initialized) { return; }
    float mix = 0.0f;
    if (!g_bridge.menu_muted && !g_bridge.turbo_muted && !g_bridge.apt_muted) {
        mix = g_bridge.global_volume * g_bridge.user_volume * ((float)MSU1.volume / 255.0f);
    }
    g_bridge.backend.set_mix(mix);
}
} // namespace

namespace {

// Data-track read-ahead ring (phase B). Producer = mixing thread
// (msu3dsDataPrefetchFill), consumer = emulation thread via the msu1 core
// prefetch hook. The ring lock is a LEAF: nothing else is acquired while
// holding it, and both critical sections are memcpy/index-sized — the
// consumer never touches the mixer's long-held snesAccessLock.
struct PrefetchRing {
    uint8_t* buf;
    uint32_t cap;
    uint32_t rd;            // physical index of the window's first byte
    uint32_t avail;         // valid bytes in the window
    uint32_t file_pos_next; // file offset one past the window's last byte
    uint32_t gen;           // bumped on every window reset (miss/seek/event)
    FILE*    prod_file;     // producer's own handle on <base>.msu
    uint32_t prod_pos;      // producer file position (UINT32_MAX = unknown)
    void (*lock)(void);
    void (*unlock)(void);
};
PrefetchRing g_ring = {};

inline void ring_lock(void)   { if (g_ring.lock)   { g_ring.lock(); } }
inline void ring_unlock(void) { if (g_ring.unlock) { g_ring.unlock(); } }

// caller must hold the ring lock
void ring_reset_locked(uint32_t pos)
{
    g_ring.rd = 0;
    g_ring.avail = 0;
    g_ring.file_pos_next = pos;
    g_ring.gen++;
}

void ring_close_producer(void)
{
    if (g_ring.prod_file != nullptr) { fclose(g_ring.prod_file); g_ring.prod_file = nullptr; }
    g_ring.prod_pos = UINT32_MAX;
}

constexpr uint32_t PREFETCH_MAX_FILL_PER_TICK = 32 * 1024;

// serialises the producer's file handle between the fill (mixing thread,
// outside snesAccessLock since the SD read took several ms with the emu
// thread blocked on port writes behind it) and init/teardown (emu thread)
// (hooks like the ring lock: null on the host tests)
void (*g_prod_lock)(void) = nullptr;
void (*g_prod_unlock)(void) = nullptr;
inline void prod_lock(void)   { if (g_prod_lock)   { g_prod_lock(); } }
inline void prod_unlock(void) { if (g_prod_unlock) { g_prod_unlock(); } }

} // namespace

void msu3dsDataPrefetchInit(uint8_t* storage, uint32_t capacity)
{
    prod_lock();
    ring_close_producer();
    prod_unlock();
    g_ring.buf = (capacity > 0) ? storage : nullptr;
    g_ring.cap = (storage != nullptr) ? capacity : 0;
    ring_lock();
    ring_reset_locked(0);
    ring_unlock();
}

void msu3dsDataPrefetchLocks(void (*lock)(void), void (*unlock)(void))
{
    g_ring.lock = lock;
    g_ring.unlock = unlock;
}

void msu3dsDataPrefetchProducerLocks(void (*lock)(void), void (*unlock)(void))
{
    g_prod_lock = lock;
    g_prod_unlock = unlock;
}

uint32_t msu3dsDataPrefetchRead(uint32_t pos, uint8_t* dst, uint32_t count)
{
    if (g_ring.buf == nullptr || count == 0) { return 0; }
    ring_lock();
    uint32_t win_start = g_ring.file_pos_next - g_ring.avail;
    uint32_t served = 0;
    if (g_ring.avail != 0 && pos >= win_start && pos < g_ring.file_pos_next) {
        uint32_t skip = pos - win_start;
        g_ring.rd = (g_ring.rd + skip) % g_ring.cap;
        g_ring.avail -= skip;
        served = count;
        if (served > g_ring.avail) { served = g_ring.avail; }
        uint32_t first = g_ring.cap - g_ring.rd;
        if (first > served) { first = served; }
        memcpy(dst, g_ring.buf + g_ring.rd, first);
        if (served > first) { memcpy(dst + first, g_ring.buf, served - first); }
        g_ring.rd = (g_ring.rd + served) % g_ring.cap;
        g_ring.avail -= served;
    } else {
        // miss: re-base the window so the producer prefetches from here on
        ring_reset_locked(pos);
    }
    ring_unlock();
    return served;
}

static void msu3dsDataPrefetchFillLocked(void);

void msu3dsDataPrefetchFill(void)
{
    prod_lock();
    msu3dsDataPrefetchFillLocked();
    prod_unlock();
}

// mixing thread, after snesAccessLock is released
void msu3dsDataPrefetchTick(void)
{
    if (!g_bridge.initialized || g_bridge.drain_active) { return; }
    msu3dsDataPrefetchFill();
}

static void msu3dsDataPrefetchFillLocked(void)
{
    if (g_ring.buf == nullptr) { return; }
    if (!MSU1.enabled || MSU1.data_size == 0 || MSU1.base_path[0] == '\0') {
        ring_close_producer();
        return;
    }
    if (g_ring.prod_file == nullptr) {
        char path[MSU1_MAX_BASE_PATH + 8];
        int n = snprintf(path, sizeof(path), "%s.msu", MSU1.base_path);
        if (n <= 0 || (size_t)n >= sizeof(path)) { return; }
        g_ring.prod_file = fopen(path, "rb");
        if (g_ring.prod_file == nullptr) { return; }
        g_ring.prod_pos = UINT32_MAX;
    }

    ring_lock();
    uint32_t my_gen = g_ring.gen;
    uint32_t target = g_ring.file_pos_next;
    uint32_t space  = g_ring.cap - g_ring.avail;
    uint32_t wr     = (g_ring.rd + g_ring.avail) % g_ring.cap;
    ring_unlock();

    if (space == 0 || target >= MSU1.data_size) { return; }
    uint32_t want = MSU1.data_size - target;
    if (want > space) { want = space; }
    if (want > PREFETCH_MAX_FILL_PER_TICK) { want = PREFETCH_MAX_FILL_PER_TICK; }
    uint32_t span = g_ring.cap - wr;              // one contiguous span per tick
    if (want > span) { want = span; }

    if (g_ring.prod_pos != target) {
        if (fseek(g_ring.prod_file, (long)target, SEEK_SET) != 0) { return; }
        g_ring.prod_pos = target;
    }
    // fread OUTSIDE the lock: the free region belongs to the producer unless
    // the generation changes, in which case the bytes are discarded below.
    size_t got = fread(g_ring.buf + wr, 1, want, g_ring.prod_file);
    g_ring.prod_pos += (uint32_t)got;

    ring_lock();
    if (g_ring.gen == my_gen && got > 0) {
        g_ring.avail += (uint32_t)got;
        g_ring.file_pos_next += (uint32_t)got;
    }
    ring_unlock();
}

bool msu3dsInitialize(const Msu1AudioBackend& backend,
                      int16_t* staging, uint32_t staging_samples)
{
    if (backend.init_channel == nullptr || backend.set_mix == nullptr
     || backend.queue_buffer == nullptr || backend.free_buffer_count == nullptr
     || backend.total_buffer_count == nullptr || backend.buffer_capacity_samples == nullptr
     || backend.clear_queue == nullptr || backend.shutdown_channel == nullptr) {
        return false;
    }
    if (staging == nullptr) { return false; }
    if (staging_samples < backend.buffer_capacity_samples()) { return false; }
    if (!backend.init_channel(MSU1_SAMPLE_RATE)) { return false; }
    reset_bridge();
    g_bridge.initialized     = true;
    g_bridge.backend         = backend;
    g_bridge.staging         = staging;
    g_bridge.staging_samples = staging_samples;
    g_bridge.global_volume   = 1.0f;
    g_bridge.user_volume     = 1.0f;
    MSU1.volume_changed_cb   = bridge_volume_cb;
    msu1_set_data_prefetch(msu3dsDataPrefetchRead);
    apply_mix();
    return true;
}

void msu3dsFinalize(void)
{
    ring_close_producer();
    if (!g_bridge.initialized) { return; }
    g_bridge.backend.clear_queue();
    g_bridge.backend.shutdown_channel();
    MSU1.volume_changed_cb = nullptr;
    reset_bridge();
}

void msu3dsSetUserVolume(float factor)
{
    if (!g_bridge.initialized) { return; }
    if (factor < 0.0f) { factor = 0.0f; }
    if (factor > 2.0f) { factor = 2.0f; }
    g_bridge.user_volume = factor;
    apply_mix();
}

void msu3dsSetGlobalVolume(float factor)
{
    // Callers may run before install (snd3dsInitialize applies the volume
    // before msu3dsNdspInstall); settings3dsUpdate re-applies it after
    // install on every ROM load/resume, so dropping this call is safe.
    if (!g_bridge.initialized) { return; }
    if (factor < 0.0f) { factor = 0.0f; }
    if (factor > 2.0f) { factor = 2.0f; }
    g_bridge.global_volume = factor;
    apply_mix();
}

uint32_t msu3dsGetUnderrunCount(void) { return g_bridge.underruns; }
bool     msu3dsIsMuted(void)
{ return g_bridge.menu_muted || g_bridge.turbo_muted || g_bridge.apt_muted; }

void msu3dsFillAudio(void)
{
    if (!g_bridge.initialized) { return; }
    // Drain contract: queue NOTHING — the channel playing out its already
    // queued buffers IS the drained state. All emu-thread clear_queue events
    // (RomUnload / SavestateLoaded) execute inside drain windows, so never
    // concurrently with a backend queue_buffer call.
    if (g_bridge.drain_active) { if (MSU1.enabled) { flow_note(MSU_FLOW_DRAIN); } return; }
    if (!MSU1.enabled) { return; }        // zero-cost path when no MSU-1 game is loaded
    const bool playing = (MSU1.status & MSU1_FLAG_AUDIO_PLAYING) != 0;
    // Menu/APT pause must FREEZE the track position (spec section 6 row 1):
    // keep the channel fed with silence but consume no PCM. Turbo only mutes
    // the mix and keeps consuming (fast-forward drift is inherent).
    const bool frozen = g_bridge.menu_muted || g_bridge.apt_muted;
    if (playing && !frozen && g_bridge.queued_since_clear
        && g_bridge.backend.free_buffer_count() == g_bridge.backend.total_buffer_count()) {
        g_bridge.underruns++;
        msu1_diag("audio underrun #%u (track %u)",
                  (unsigned)g_bridge.underruns, (unsigned)MSU1.current_track);
    }
    bool queued = false, pcm = false;
    while (g_bridge.backend.free_buffer_count() > 0) {
        uint32_t cap_samples = g_bridge.backend.buffer_capacity_samples();
        uint32_t cap_bytes   = cap_samples * MSU1_BYTES_PER_SAMPLE;
        uint32_t got = 0;
        if (playing && !frozen) {
            got = msu1_read_audio(MSU1, (uint8_t*)g_bridge.staging, cap_bytes);
        }
        if (got < cap_bytes) {
            memset((uint8_t*)g_bridge.staging + got, 0, cap_bytes - got);
        }
        if (!g_bridge.backend.queue_buffer(g_bridge.staging, cap_samples)) { break; }
        queued = true;
        if (got > 0) { g_bridge.queued_since_clear = true; pcm = true; }
    }
    // a fill that found no free buffer says nothing new
    if (!playing)     { flow_note(MSU_FLOW_STOPPED); }
    else if (frozen)  { flow_note(MSU_FLOW_FROZEN); }
    else if (queued)  { flow_note(pcm ? MSU_FLOW_FLOWING : MSU_FLOW_EMPTY); }
}

void msu3dsOnEvent(Msu1Event event)
{
    if (!g_bridge.initialized) { return; }
    switch (event) {
        case Msu1Event::MenuEnter:   g_bridge.menu_muted = true;   apply_mix(); return;
        case Msu1Event::MenuExit:    g_bridge.menu_muted = false;  apply_mix(); return;
        case Msu1Event::MixerDrain:  g_bridge.drain_active = true;              return;
        case Msu1Event::MixerResume: g_bridge.drain_active = false;             return;
        case Msu1Event::TurboOn:     g_bridge.turbo_muted = true;  apply_mix(); return;
        case Msu1Event::TurboOff:    g_bridge.turbo_muted = false; apply_mix(); return;
        case Msu1Event::AptSuspend:  g_bridge.apt_muted = true;    apply_mix(); return;
        case Msu1Event::AptResume:   g_bridge.apt_muted = false;   apply_mix(); return;
        case Msu1Event::RomUnload:
            g_bridge.backend.clear_queue();
            g_bridge.queued_since_clear = false;
            ring_close_producer();
            ring_lock(); ring_reset_locked(0); ring_unlock();
            S9xMSU1Shutdown();
            apply_mix();
            return;
        case Msu1Event::SavestateLoaded:
            g_bridge.backend.clear_queue();
            g_bridge.queued_since_clear = false;
            ring_lock(); ring_reset_locked(MSU1.data_pos); ring_unlock();
            apply_mix();
            return;
        case Msu1Event::VolumeChanged: apply_mix(); return;
        case Msu1Event::ConsoleReset:
            g_bridge.backend.clear_queue();
            g_bridge.queued_since_clear = false;
            ring_lock(); ring_reset_locked(0); ring_unlock();
            msu1_soft_reset(MSU1);
            apply_mix();
            return;
        case Msu1Event::AppExit:       msu3dsFinalize(); return;
        case Msu1Event::Count:         return;
    }
}


//---------------------------------------------------------------------------
// Decoded-audio read-ahead (issue #55). The producer owns its OWN decoder
// on the current track file - the msu1 core's decoder goes cold while the
// prefetch hook is installed - so loop seeks (hundreds of ms on FLAC) run
// here, never under snesAccessLock and never on the mixer thread. The ring
// lock is a LEAF like the data ring's: both critical sections are
// memcpy/index-sized, and the producer takes no other lock.
//---------------------------------------------------------------------------
namespace {

constexpr uint32_t AUDIO_READAHEAD_SCRATCH = 32 * 1024;

struct AudioReadahead {
    MsuAudioRing ring;
    void (*lock)(void);
    void (*unlock)(void);

    // adopt request: written by the notify hook (emu thread, SNES lock
    // held), consumed by the tick. Guarded by the leaf lock.
    bool     adopt_pending;
    uint64_t notify_tick;    // when the stream change was posted (adopt latency diag)
    bool     want_stream;    // a playable track is loaded
    bool     is_flac;
    uint32_t size;           // bytes past header
    uint32_t loop_bytes;
    uint32_t pos;            // play position at notify time
    char     path[MSU1_MAX_BASE_PATH + 16];

    // producer-owned; tick thread only
    FILE*    pcm;
    drflac*  flac;
    uint32_t decoder_pos;    // logical pos the decoder reads next (UINT32_MAX = unknown)
    bool     first_data_due; // an adopt whose first bytes have not reached the ring yet (diag)
    uint64_t tick_start;     // the last tick's start and end (msu_flow.h, msu_tick_late)
    uint64_t tick_end;
    char     open_path[MSU1_MAX_BASE_PATH + 16];
    uint8_t  scratch[AUDIO_READAHEAD_SCRATCH];
};
AudioReadahead g_audio_ra = {};

inline void ra_lock(void)   { if (g_audio_ra.lock)   { g_audio_ra.lock(); } }
inline void ra_unlock(void) { if (g_audio_ra.unlock) { g_audio_ra.unlock(); } }

void ra_close_decoder(void)
{
    if (g_audio_ra.pcm != nullptr)  { fclose(g_audio_ra.pcm); g_audio_ra.pcm = nullptr; }
    if (g_audio_ra.flac != nullptr) { drflac_close(g_audio_ra.flac); g_audio_ra.flac = nullptr; }
    g_audio_ra.open_path[0] = '\0';
    g_audio_ra.decoder_pos = UINT32_MAX;
}

// Snapshot the audio stream for the producer. Runs on the emulation thread
// with the SNES lock held (msu1's notify contract), so reading MSU1 here is
// safe; only the leaf lock guards the handoff to the tick thread.
void ra_on_stream_change(const Msu1State* st)
{
    bool ready = st->enabled
        && (st->audio_file != nullptr || st->audio_flac != nullptr)
        && st->audio_size > 0;
    char path[sizeof(g_audio_ra.path)];
    path[0] = '\0';
    if (ready) {
        const char* ext = (st->audio_flac != nullptr) ? ".flac" : ".pcm";
        if (!msu1_build_track_path_ext(st->base_path, st->current_track,
                                       ext, path, sizeof(path))) {
            ready = false;
        }
    }
    ra_lock();
    g_audio_ra.adopt_pending = true;
    g_audio_ra.notify_tick   = ra_ticks();
    g_audio_ra.want_stream   = ready;
    g_audio_ra.is_flac       = st->audio_flac != nullptr;
    g_audio_ra.size          = st->audio_size;
    g_audio_ra.loop_bytes    = st->audio_loop_point * MSU1_BYTES_PER_SAMPLE;
    g_audio_ra.pos           = st->audio_play_pos;
    memcpy(g_audio_ra.path, path, sizeof(path));
    if (ready) {
        // rebase the window at the new position; the consumer serves
        // silence (alive) until the producer lands data here. producer_ok
        // must say so explicitly: a previous failed track (Zelda MSU's
        // missing track 0) had left it false, the next track's fills all
        // counted as stalls, and the track "gave up" a second before the
        // read-ahead adopted it (Jorge's Old 3DS log, 2026-09-26).
        g_audio_ra.ring.reset(g_audio_ra.pos, g_audio_ra.size, g_audio_ra.loop_bytes);
        g_audio_ra.ring.producer_ok = true;
    } else {
        g_audio_ra.ring.reset(0, 0, 0);
        g_audio_ra.ring.producer_ok = false;
    }
    ra_unlock();
}

// Producer decoder positioning; monolithic seeks are fine on this thread.
bool ra_decoder_seek(uint32_t pos)
{
    if (g_audio_ra.flac != nullptr) {
        if (drflac_seek_to_pcm_frame(g_audio_ra.flac,
                pos / MSU1_BYTES_PER_SAMPLE) == DRFLAC_FALSE) { return false; }
    } else if (g_audio_ra.pcm != nullptr) {
        if (fseek(g_audio_ra.pcm,
                  (long)(MSU1_PCM_HEADER_SIZE + pos), SEEK_SET) != 0) { return false; }
    } else {
        return false;
    }
    g_audio_ra.decoder_pos = pos;
    return true;
}

uint32_t ra_decoder_read(uint8_t* dst, uint32_t bytes)
{
    if (g_audio_ra.flac != nullptr) {
        drflac_uint64 frames = bytes / MSU1_BYTES_PER_SAMPLE;
        if (frames == 0) { return 0; }
        drflac_uint64 got = drflac_read_pcm_frames_s16(g_audio_ra.flac, frames,
                                                       (drflac_int16*)dst);
        return (uint32_t)(got * MSU1_BYTES_PER_SAMPLE);
    }
    if (g_audio_ra.pcm != nullptr) {
        return (uint32_t)fread(dst, 1, bytes, g_audio_ra.pcm);
    }
    return 0;
}

} // namespace

void msu3dsAudioReadaheadLocks(void (*lock)(void), void (*unlock)(void))
{
    g_audio_ra.lock = lock;
    g_audio_ra.unlock = unlock;
}

void msu3dsAudioReadaheadInit(uint8_t* storage, uint32_t capacity)
{
    ra_close_decoder();
    g_audio_ra.ring.init(storage, capacity);
    g_audio_ra.adopt_pending = false;
    g_audio_ra.want_stream = false;
    if (g_audio_ra.ring.valid()) {
        msu1_set_audio_prefetch(msu3dsAudioReadaheadRead);
        msu1_set_audio_notify(ra_on_stream_change);
    }
}

void msu3dsAudioReadaheadStop(void)
{
    msu1_set_audio_prefetch(nullptr);
    msu1_set_audio_notify(nullptr);
    ra_close_decoder();
    ra_lock();
    g_audio_ra.ring.init(nullptr, 0);
    ra_unlock();
}

uint32_t msu3dsAudioReadaheadRead(uint32_t pos, uint8_t* dst, uint32_t count, bool* alive)
{
    ra_lock();
    uint32_t got = g_audio_ra.ring.serve(pos, dst, count, alive);
    ra_unlock();
    return got;
}

// read by the read-ahead thread to pace itself: 8 ms with an MSU-1 game,
// 50 ms otherwise (it woke and took ra_lock on syscore every 8 ms for nothing)
static std::atomic<bool> g_audio_ra_active{false};
bool msu3dsAudioReadaheadActive(void) { return g_audio_ra_active.load(); }

static void ra_tick(void);

// The tick, between two stamps: a line when this one started late or the
// one before it ran long. Either leaves the ring dry and the music silent,
// and neither had a line of its own.
void msu3dsAudioReadaheadTick(void)
{
    const uint64_t t0 = ra_ticks();
    if (g_audio_ra.tick_end != 0 && g_audio_ra_active.load()) {
        const unsigned long long asleepMs = (t0 - g_audio_ra.tick_end) / RA_TICKS_PER_MS;
        const unsigned long long insideMs = (g_audio_ra.tick_end - g_audio_ra.tick_start) / RA_TICKS_PER_MS;
        if (msu_tick_late(asleepMs, insideMs)) {
            msu1_diag("readahead tick late: %u ms since the last one ended (asks for 8), which took %u ms",
                      (unsigned)asleepMs, (unsigned)insideMs);
        }
    }
    g_audio_ra.tick_start = t0;
    ra_tick();
    g_audio_ra.tick_end = ra_ticks();
}

static void ra_tick(void)
{
    if (!g_audio_ra.ring.valid()) { return; }
    g_audio_ra_active = MSU1.enabled;

    ra_lock();
    bool adopt = g_audio_ra.adopt_pending;
    g_audio_ra.adopt_pending = false;
    bool want = g_audio_ra.want_stream;
    bool is_flac = g_audio_ra.is_flac;
    char path[sizeof(g_audio_ra.path)];
    memcpy(path, g_audio_ra.path, sizeof(path));
    ra_unlock();

    if (adopt) {
        uint64_t adoptT0 = ra_ticks();
        if (!want) {
            ra_close_decoder();
            msu1_diag("readahead adopt: no stream (decoder closed)");
            return;
        }
        uint32_t openMs = 0;
        if (strcmp(g_audio_ra.open_path, path) != 0) {
            ra_close_decoder();
            if (is_flac) {
                g_audio_ra.flac = drflac_open_file(path, NULL);
            } else {
                g_audio_ra.pcm = fopen(path, "rb");
            }
            if (g_audio_ra.pcm == nullptr && g_audio_ra.flac == nullptr) {
                ra_lock();
                g_audio_ra.ring.producer_ok = false;
                ra_unlock();
                return;
            }
            memcpy(g_audio_ra.open_path, path, sizeof(g_audio_ra.open_path));
            g_audio_ra.decoder_pos = UINT32_MAX;
            openMs = (uint32_t)((ra_ticks() - adoptT0) / 268123u);
        }
        // wait = notify -> this tick (the thread's latency: on an Old 3DS
        // it shares the 30% syscore slice with the mixer), open = decoder
        msu1_diag("readahead adopt: pos %u%s (wait %ums, open %ums)", (unsigned)g_audio_ra.pos,
                  g_audio_ra.flac != nullptr ? " (flac)" : "",
                  (unsigned)((adoptT0 - g_audio_ra.notify_tick) / 268123u), (unsigned)openMs);
        g_audio_ra.first_data_due = true;
    }
    if (!want) { return; }

    uint32_t first_data_at = UINT32_MAX, first_data_ms = 0;
    // Fill until the ring is full or the consumer resets under us. Each
    // chunk is seam-bounded by the ring, so the decoder jump to the loop
    // point happens exactly once per lap - here, off the mixer thread.
    while (true) {
        ra_lock();
        // A notify landed mid-fill: the decoder no longer matches the
        // stream, so every further byte it produces would be the OLD
        // track tagged with NEW positions. Stop; the next tick adopts.
        bool stream_changed = g_audio_ra.adopt_pending;
        uint32_t chunk = g_audio_ra.ring.producer_chunk(AUDIO_READAHEAD_SCRATCH);
        uint32_t ppos  = g_audio_ra.ring.prod_pos;
        uint32_t gen   = g_audio_ra.ring.gen;
        ra_unlock();
        if (stream_changed || chunk == 0) { break; }

        if (g_audio_ra.decoder_pos != ppos) {
            uint64_t seekT0 = ra_ticks();
            bool sought = ra_decoder_seek(ppos);
            uint32_t seekMs = (uint32_t)((ra_ticks() - seekT0) / 268123u);
            if (seekMs >= 50 || !sought) {
                msu1_diag("readahead seek to %u: %ums%s",
                          (unsigned)ppos, (unsigned)seekMs,
                          sought ? "" : " FAILED");
            }
            if (!sought) {
                ra_lock();
                g_audio_ra.ring.producer_ok = false;
                ra_unlock();
                break;
            }
        }
        uint32_t got = ra_decoder_read(g_audio_ra.scratch, chunk);
        if (got == 0) {
            // short file or persistent decode error: the stream cannot
            // reach audio_size, so stall the track out honestly
            ra_lock();
            if (g_audio_ra.ring.gen == gen) { g_audio_ra.ring.producer_ok = false; }
            ra_unlock();
            break;
        }
        g_audio_ra.decoder_pos += got;

        ra_lock();
        if (g_audio_ra.ring.gen == gen) {
            g_audio_ra.ring.append(g_audio_ra.scratch, got);
            g_audio_ra.ring.producer_ok = true;
            if (g_audio_ra.first_data_due) {
                g_audio_ra.first_data_due = false;
                first_data_at = ppos;
                first_data_ms = (uint32_t)((ra_ticks() - g_audio_ra.notify_tick) / RA_TICKS_PER_MS);
            }
            // the append may have wrapped prod_pos at the seam; the next
            // loop iteration sees decoder_pos != prod_pos and seeks
        } else {
            // consumer reset raced this chunk: drop it and resync
            g_audio_ra.decoder_pos = UINT32_MAX;
        }
        ra_unlock();
        if (first_data_at != UINT32_MAX) {     // outside the leaf lock
            msu1_diag("readahead first data: %u bytes at %u, %u ms after the notify",
                      (unsigned)got, (unsigned)first_data_at, (unsigned)first_data_ms);
            first_data_at = UINT32_MAX;
        }
    }
}
