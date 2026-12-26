#include "doctest.h"
#include "../source/3dsbgfill.h"

TEST_CASE("bg fill: the extension covers fillWidth pixels on each side, 8 a cell") {
    for (int fillWidth = 1; fillWidth <= 16; ++fillWidth) {
        int back = 0, forward = 0, backCells = 0, forwardCells = 0;
        for (int cell = 0; cell < 4; ++cell) {
            const int b = bgFillBackWidth(fillWidth, cell + 1);
            const int f = bgFillForwardWidth(fillWidth, cell);
            CHECK(b >= 0); CHECK(b <= 8);
            CHECK(b == f);                          // the two sides mirror each other
            back += b; forward += f;
            backCells += b ? 1 : 0; forwardCells += f ? 1 : 0;
        }
        CHECK(back == fillWidth);
        CHECK(forward == fillWidth);
        CHECK(backCells == bgFillCells(fillWidth));
        CHECK(forwardCells == bgFillCells(fillWidth));
    }
}

TEST_CASE("bg fill: the nearest cell takes the full 8 pixels before the next one starts") {
    CHECK(bgFillBackWidth(5, 1) == 5);
    CHECK(bgFillBackWidth(5, 2) == 0);
    CHECK(bgFillBackWidth(8, 1) == 8);
    CHECK(bgFillBackWidth(8, 2) == 0);
    CHECK(bgFillBackWidth(9, 1) == 8);
    CHECK(bgFillBackWidth(9, 2) == 1);
    CHECK(bgFillBackWidth(16, 2) == 8);
    CHECK(bgFillBackWidth(16, 3) == 0);
    CHECK(bgFillForwardWidth(14, 0) == 8);
    CHECK(bgFillForwardWidth(14, 1) == 6);
    CHECK(bgFillForwardWidth(14, 2) == 0);
}

TEST_CASE("bg fill: no width, no cells") {
    CHECK(bgFillCells(0) == 0);
    CHECK(bgFillBackWidth(0, 1) == 0);
    CHECK(bgFillForwardWidth(0, 0) == 0);
    CHECK(bgFillCells(1) == 1);
    CHECK(bgFillCells(8) == 1);
    CHECK(bgFillCells(9) == 2);
    CHECK(bgFillCells(16) == 2);
}
