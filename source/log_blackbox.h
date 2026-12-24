#ifndef LOG_BLACKBOX_H
#define LOG_BLACKBOX_H

#include <stddef.h>
#include <string.h>

// The session log is truncated at boot, so a freeze that needs the power
// button used to take its evidence with it. A log that does not end with
// the close marker is set aside at the next boot (one file, replaced) and
// Send Log carries its tail ahead of the running session's.

#define LOG_CLOSE_MARKER      "[log] closed"
#define LOG_UNCLEAN_TAIL_MAX  12000   // bytes of the set-aside log Send Log carries
#define LOG_CLOSE_SCAN_BYTES  256     // the marker is the last line: this much of the tail is read

// true when the tail of a log file shows the session closed it; an empty
// file counts as closed (nothing worth keeping)
static inline bool log_closed_cleanly(const char* tail, size_t n)
{
    if (n == 0) return true;
    if (tail == NULL) return false;
    const size_t m = sizeof(LOG_CLOSE_MARKER) - 1;
    if (n < m) return false;
    for (size_t i = 0; i + m <= n; i++)
        if (memcmp(tail + i, LOG_CLOSE_MARKER, m) == 0) return true;
    return false;
}

// ---- a session that froze and came back ---------------------------------
//
// A freeze that ends by itself leaves a clean log: the session goes on, is
// closed, and the next boot truncated it (Jorge, 2026-12-23: the game froze
// for seconds with MSU-1 playing, he reopened the emulator to send the log
// and only the boot of the new session arrived). So a cleanly closed log is
// set aside too (one file, replaced at every boot), and Send Log carries
// from it the lines around each stall report, which the watchdog also
// writes into the session log. The same excerpts are taken from the part
// of the running session's log that its tail does not reach.

#define LOG_STALL_MARKER  "[stall] no frame ended"
#define LOG_STALL_KEEP    2       // the last stalls of a log
#define LOG_STALL_BEFORE  4000    // bytes of log ahead of a stall report
#define LOG_STALL_AFTER   2000    // ...and after it (the frames-run-again line and what followed)

// finds the marker in a file fed in chunks of any size; keeps the offsets
// of the last LOG_STALL_KEEP, oldest first
typedef struct {
    long offs[LOG_STALL_KEEP];
    int  count;
    long pos;                                  // bytes fed so far
    char carry[sizeof(LOG_STALL_MARKER)];      // the last bytes fed, less than one marker
    int  carryLen;
} LogStallScan;

static inline void log_stall_scan_reset(LogStallScan* s) { memset(s, 0, sizeof(*s)); }

static inline void log_stall_scan_feed(LogStallScan* s, const char* buf, size_t n)
{
    const size_t m = sizeof(LOG_STALL_MARKER) - 1;
    const size_t c = (size_t)s->carryLen, total = c + n;
    for (size_t k = 0; k + m <= total; k++) {
        bool hit;
        if (k >= c) {
            hit = memcmp(buf + (k - c), LOG_STALL_MARKER, m) == 0;
        } else {
            hit = true;
            for (size_t j = 0; hit && j < m; j++) {
                const char ch = k + j < c ? s->carry[k + j] : buf[k + j - c];
                hit = ch == LOG_STALL_MARKER[j];
            }
        }
        if (!hit) continue;
        if (s->count == LOG_STALL_KEEP) {
            for (int i = 1; i < LOG_STALL_KEEP; i++) s->offs[i - 1] = s->offs[i];
            s->count--;
        }
        s->offs[s->count++] = s->pos - (long)c + (long)k;
    }
    // what a marker starting in this chunk could still need
    const size_t keep = total < m - 1 ? total : m - 1;
    char next[sizeof(LOG_STALL_MARKER)];
    for (size_t j = 0; j < keep; j++) {
        const size_t at = total - keep + j;
        next[j] = at < c ? s->carry[at] : buf[at - c];
    }
    memcpy(s->carry, next, keep);
    s->carryLen = (int)keep;
    s->pos += (long)n;
}

typedef struct { long from, to; } LogSpan;     // [from, to) in the file

// the byte ranges to carry for the stalls found, inside [0, size): each
// from `before` bytes ahead of the report to `after` bytes past it, joined
// when they touch. Returns how many (at most LOG_STALL_KEEP).
static inline int log_stall_windows(const long* offs, int count, long size, long before, long after, LogSpan* out)
{
    int n = 0;
    for (int i = 0; i < count; i++) {
        long from = offs[i] - before, to = offs[i] + after;
        if (from < 0) from = 0;
        if (to > size) to = size;
        if (to <= from) continue;
        if (n > 0 && from <= out[n - 1].to) { if (to > out[n - 1].to) out[n - 1].to = to; }
        else { out[n].from = from; out[n].to = to; n++; }
    }
    return n;
}

// a range read from the middle of a log starts and ends inside a line:
// the whole lines of it. cutHead: the range does not start at the file's
// first byte; cutTail: it does not end at its last
static inline void log_span_whole_lines(const char* buf, size_t n, bool cutHead, bool cutTail, size_t* off, size_t* len)
{
    size_t a = 0, b = n;
    if (cutHead) {
        const char* nl = (const char*)memchr(buf, '\n', n);
        a = nl ? (size_t)(nl - buf) + 1 : n;
    }
    if (cutTail) {
        while (b > a && buf[b - 1] != '\n') b--;
    }
    *off = a; *len = b - a;
}

#endif
