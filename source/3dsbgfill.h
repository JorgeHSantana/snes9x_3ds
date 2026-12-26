#ifndef _3DSBGFILL_H_
#define _3DSBGFILL_H_

// Priority-gap fill (issue #70), the arithmetic of it.
//
// A BG whose two tile priorities sit at different stereo depths opens a
// strip of fillWidth pixels (1..16) where a tile of one priority meets a
// tile of the other. The walk closes it by drawing the tiles of the fill
// priority again over their other-priority neighbours, 8-pixel cell by
// cell: behind a fill tile, over the run of other cells just passed, and
// ahead of it, into the run that follows.
//
// These give how wide the extension is in each cell. The walk keeps the
// run (cells of the other priority since the last fill tile) and draws.

// cells a fill tile extends into on each side
static inline int bgFillCells(int fillWidth)
{
    return (fillWidth + 7) >> 3;
}

// pixels of the extension in the cell `back` cells behind the fill tile
// (1 = its neighbour): the cell's right-hand columns, 8 - width to 8.
// 0 when the extension does not reach that cell.
static inline int bgFillBackWidth(int fillWidth, int back)
{
    const int width = fillWidth - (back - 1) * 8;
    return width <= 0 ? 0 : (width > 8 ? 8 : width);
}

// pixels of the extension in a cell ahead of the fill tile, otherRun
// other-priority cells after it (0 = its neighbour): the cell's left-hand
// columns, 0 to width. 0 when the extension does not reach that cell.
static inline int bgFillForwardWidth(int fillWidth, int otherRun)
{
    const int width = fillWidth - otherRun * 8;
    return width <= 0 ? 0 : (width > 8 ? 8 : width);
}

#endif
