#include "doctest.h"
#include "log_blackbox.h"
#include <string>
#include <stdio.h>

TEST_CASE("log black box: an empty log has nothing to keep") {
    CHECK(log_closed_cleanly("", 0));
    CHECK(log_closed_cleanly(NULL, 0));
}

TEST_CASE("log black box: the close marker on the last line means a clean exit") {
    const char* t = "[12.345] something\n[12.400] " LOG_CLOSE_MARKER "\n";
    CHECK(log_closed_cleanly(t, strlen(t)));
}

TEST_CASE("log black box: a log cut by a freeze is not clean") {
    const char* t = "[12.345] [mark] pause: backdrop pass 0\n";
    CHECK_FALSE(log_closed_cleanly(t, strlen(t)));
    CHECK_FALSE(log_closed_cleanly("abc", 3));          // shorter than the marker
    CHECK_FALSE(log_closed_cleanly(NULL, 10));
}

TEST_CASE("log black box: a marker cut short does not count") {
    const char* t = "[12.400] [log] close";
    CHECK_FALSE(log_closed_cleanly(t, strlen(t)));
}

namespace {
// a log of `lines` lines of 40 bytes with a stall report at the given line numbers
std::string logWithStalls(int lines, const int* at, int n) {
    std::string s;
    for (int i = 0; i < lines; i++) {
        bool stall = false;
        for (int k = 0; k < n; k++) stall = stall || at[k] == i;
        char line[64];
        if (stall) snprintf(line, sizeof(line), "[%02d.000] " LOG_STALL_MARKER " 2s\n", i % 100);
        else snprintf(line, sizeof(line), "[%02d.000] line %06d of the session log\n", i % 100, i);
        s += line;
    }
    return s;
}
void scanIn(LogStallScan* sc, const std::string& s, size_t chunk) {
    log_stall_scan_reset(sc);
    for (size_t i = 0; i < s.size(); i += chunk) log_stall_scan_feed(sc, s.data() + i, s.size() - i < chunk ? s.size() - i : chunk);
}
}

TEST_CASE("log black box: the stall scan finds the reports whatever the chunk size") {
    const int at[2] = { 30, 170 };
    const std::string s = logWithStalls(300, at, 2);
    const long want0 = (long)s.find(LOG_STALL_MARKER), want1 = (long)s.find(LOG_STALL_MARKER, (size_t)want0 + 1);
    const size_t chunks[] = { 1, 2, 7, 21, 22, 23, 64, 4096, 100000 };
    for (size_t c : chunks) {
        LogStallScan sc; scanIn(&sc, s, c);
        CHECK(sc.count == 2);
        CHECK(sc.offs[0] == want0);
        CHECK(sc.offs[1] == want1);
        CHECK(sc.pos == (long)s.size());
    }
}

TEST_CASE("log black box: the stall scan keeps the last reports and finds none in a quiet log") {
    const int at[4] = { 10, 60, 110, 160 };
    const std::string s = logWithStalls(200, at, 4);
    LogStallScan sc; scanIn(&sc, s, 50);
    CHECK(sc.count == LOG_STALL_KEEP);
    size_t p = 0; long all[4];
    for (int i = 0; i < 4; i++) { p = s.find(LOG_STALL_MARKER, p); all[i] = (long)p; p++; }
    CHECK(sc.offs[0] == all[2]);
    CHECK(sc.offs[1] == all[3]);
    const std::string quiet = logWithStalls(200, at, 0);
    scanIn(&sc, quiet, 33);
    CHECK(sc.count == 0);
    // a marker cut by the end of the file is not one
    const std::string cut = s.substr(0, (size_t)all[3] + 10);
    scanIn(&sc, cut, 16);
    CHECK(sc.offs[sc.count - 1] == all[2]);
}

TEST_CASE("log black box: the windows around the stalls stay in the file and join when they touch") {
    LogSpan w[LOG_STALL_KEEP];
    const long far[2] = { 10000, 50000 };
    CHECK(log_stall_windows(far, 2, 80000, 4000, 2000, w) == 2);
    CHECK(w[0].from == 6000); CHECK(w[0].to == 12000);
    CHECK(w[1].from == 46000); CHECK(w[1].to == 52000);
    const long nearby[2] = { 10000, 13000 };
    CHECK(log_stall_windows(nearby, 2, 80000, 4000, 2000, w) == 1);
    CHECK(w[0].from == 6000); CHECK(w[0].to == 15000);
    const long edges[2] = { 100, 79500 };
    CHECK(log_stall_windows(edges, 2, 80000, 4000, 2000, w) == 2);
    CHECK(w[0].from == 0); CHECK(w[0].to == 2100);
    CHECK(w[1].from == 75500); CHECK(w[1].to == 80000);
    // a limit ahead of a report (the part of the log the tail already carries) cuts it out
    const long past[1] = { 9000 };
    CHECK(log_stall_windows(past, 1, 5000, 4000, 2000, w) == 0);
    const long over[1] = { 6000 };          // the report is past the limit, the lines ahead of it are not
    CHECK(log_stall_windows(over, 1, 5000, 4000, 2000, w) == 1);
    CHECK(w[0].from == 2000); CHECK(w[0].to == 5000);
    CHECK(log_stall_windows(far, 0, 80000, 4000, 2000, w) == 0);
}

TEST_CASE("log black box: a range from the middle of a log is cut to whole lines") {
    const char* t = "tail of a line\nwhole line one\nwhole line two\nstart of a li";
    size_t off, len;
    log_span_whole_lines(t, strlen(t), true, true, &off, &len);
    CHECK(std::string(t + off, len) == "whole line one\nwhole line two\n");
    log_span_whole_lines(t, strlen(t), false, true, &off, &len);
    CHECK(std::string(t + off, len) == "tail of a line\nwhole line one\nwhole line two\n");
    log_span_whole_lines(t, strlen(t), true, false, &off, &len);
    CHECK(std::string(t + off, len) == "whole line one\nwhole line two\nstart of a li");
    log_span_whole_lines("no newline at all", 17, true, true, &off, &len);
    CHECK(len == 0);
}
