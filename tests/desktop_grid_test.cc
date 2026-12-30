#include "../src/desktop_grid.h"
#include <gtest/gtest.h>
#include <string>
#include <vector>

using namespace desk;

namespace {
struct E {
    std::string name;
    bool dir = false;
    int64_t size = 0, mtime = 0;
    [[nodiscard]] bool folder() const { return dir; }
};
std::string sorted(std::vector<E> v, SortBy by) {
    std::stable_sort(v.begin(), v.end(), [&](const E& a, const E& b) { return before(a, b, by); });
    std::string out;
    for (const auto& e : v) out += e.name + " ";
    return out;
}
Grid screen() { return Grid{1000.0f, 640.0f, Size::Medium}; }   // 10 columns of 96, 6 rows of 104
}  // namespace

TEST(DesktopGrid, CellsDownTheColumnsFromTheTopLeft) {
    const Grid g = screen();
    EXPECT_EQ(10, g.cols());
    EXPECT_EQ(6, g.rows());
    EXPECT_EQ((Cell{0, 0}), g.nth(0));
    EXPECT_EQ((Cell{0, 5}), g.nth(5));
    EXPECT_EQ((Cell{1, 0}), g.nth(6));
    EXPECT_EQ((Cell{0, 0}), g.cellAt(0, 0));
    EXPECT_EQ((Cell{1, 1}), g.cellAt(Grid::kEdge + 96 + 1, Grid::kEdge + 104 + 1));
    EXPECT_EQ((Cell{9, 5}), g.cellAt(5000, 5000));              // kept on the screen
    EXPECT_FALSE(g.fits(Cell{10, 0}));
    const Box b = g.boxOf(Cell{2, 3});
    EXPECT_FLOAT_EQ(Grid::kEdge + 2 * 96, b.x);
    EXPECT_FLOAT_EQ(Grid::kEdge + 3 * 104, b.y);
}

TEST(DesktopGrid, SizesHaveTheirOwnCells) {
    Grid g = screen();
    g.size = Size::Small;
    EXPECT_GT(g.cols(), 10);
    g.size = Size::Large;
    EXPECT_LT(g.cols(), 10);
    EXPECT_GT(g.picture(), 48.0f);
    EXPECT_EQ(Size::Large, sizeOf(sizeText(Size::Large)));
    EXPECT_EQ(Size::Medium, sizeOf("nonsense"));
}

TEST(DesktopGrid, KeptPlacesWinTheRestFillTheFreeCells) {
    const Grid g = screen();
    const std::vector<std::string> names{"a", "b", "c", "d"};
    const auto cells = arrange(names, {{"c", Cell{0, 0}}, {"d", Cell{4, 2}}}, g);
    EXPECT_EQ((Cell{0, 1}), cells[0]);                         // (0,0) is c's
    EXPECT_EQ((Cell{0, 2}), cells[1]);
    EXPECT_EQ((Cell{0, 0}), cells[2]);
    EXPECT_EQ((Cell{4, 2}), cells[3]);
}

TEST(DesktopGrid, AKeptPlaceOffTheScreenOrTakenIsntUsed) {
    const Grid g = screen();
    const auto cells = arrange({"a", "b"}, {{"a", Cell{2, 2}}, {"b", Cell{2, 2}}}, g);
    EXPECT_EQ((Cell{2, 2}), cells[0]);
    EXPECT_EQ((Cell{0, 0}), cells[1]);
    const auto off = arrange({"x"}, {{"x", Cell{40, 1}}}, g);
    EXPECT_EQ((Cell{0, 0}), off[0]);
}

TEST(DesktopGrid, MoreIconsThanCellsShareTheLast) {
    Grid g{120.0f, 130.0f, Size::Medium};                      // one cell
    ASSERT_EQ(1, g.cols() * g.rows());
    const auto cells = arrange({"a", "b", "c"}, {}, g);
    EXPECT_EQ((Cell{0, 0}), cells[0]);
    EXPECT_EQ((Cell{0, 0}), cells[2]);
}

TEST(DesktopGrid, PlacesAreKeptAndReadBack) {
    const std::map<std::string, Cell> kept{{"My photo.jpg", Cell{3, 1}}, {"notes", Cell{0, 0}}, {"a b c", Cell{12, 7}}};
    EXPECT_EQ(kept, parseKept(keptText(kept)));
    // What isn't right is left out.
    const auto got = parseKept("1 2 ok\nx 2 bad\n3 4\n-1 2 neg\n5 6 has/slash\n7 8  two spaces\n");
    ASSERT_EQ(2u, got.size());
    EXPECT_EQ((Cell{1, 2}), got.at("ok"));
    EXPECT_EQ((Cell{7, 8}), got.at(" two spaces"));
}

TEST(DesktopGrid, SortByNameDateSizeAndTypeFoldersFirst) {
    const std::vector<E> v{{"b.txt", false, 30, 1}, {"a.png", false, 10, 3}, {"Zeta", true, 0, 2}, {"c.png", false, 20, 2}};
    EXPECT_EQ("Zeta a.png b.txt c.png ", sorted(v, SortBy::Name));
    EXPECT_EQ("Zeta a.png c.png b.txt ", sorted(v, SortBy::Date));     // the latest first
    EXPECT_EQ("Zeta b.txt c.png a.png ", sorted(v, SortBy::Size));     // the largest first
    EXPECT_EQ("Zeta a.png c.png b.txt ", sorted(v, SortBy::Type));     // png before txt
    EXPECT_EQ("png", ending("Photo.PNG"));
    EXPECT_EQ("", ending(".profile"));
    EXPECT_EQ("", ending("README"));
}

TEST(DesktopGrid, TheOrderIsKeptAndReadBack) {
    for (const SortBy by : {SortBy::Name, SortBy::Date, SortBy::Size, SortBy::Type}) EXPECT_EQ(by, sortOf(sortText(by)));
    EXPECT_EQ(SortBy::Name, sortOf(""));
}

TEST(DesktopGrid, ABoxPicksTheIconsItTouches) {
    const Grid g = screen();
    const std::vector<Cell> cells{{0, 0}, {0, 1}, {1, 0}, {3, 3}};
    const auto in = inBox(cells, g, between(250, 250, 0, 0));        // drawn up and to the left
    EXPECT_EQ((std::vector<size_t>{0, 1, 2}), in);
    EXPECT_TRUE(inBox(cells, g, Box{700, 600, 5, 5}).empty());
    EXPECT_FLOAT_EQ(250.0f, between(250, 250, 0, 0).w);
}

TEST(DesktopGrid, ArrowsGoToTheNearestThatWay) {
    const std::vector<Cell> cells{{0, 0}, {0, 1}, {1, 0}, {2, 3}, {3, 1}};
    EXPECT_EQ(std::optional<size_t>(1), step(cells, 0, Way::Down));
    EXPECT_EQ(std::optional<size_t>(2), step(cells, 0, Way::Right));
    EXPECT_EQ(std::nullopt, step(cells, 0, Way::Up));
    EXPECT_EQ(std::nullopt, step(cells, 0, Way::Left));
    EXPECT_EQ(std::optional<size_t>(4), step(cells, 1, Way::Right));   // the same row, though further, before one a row up
    EXPECT_EQ(std::optional<size_t>(0), step(cells, 2, Way::Left));
    EXPECT_EQ(std::optional<size_t>(0), step(cells, 99, Way::Down));   // nothing picked: the first
    EXPECT_EQ(std::nullopt, step({}, 0, Way::Down));
}

TEST(DesktopGrid, KindsByTheEnding) {
    EXPECT_EQ(Kind::Folder, kindOf("pics.png", true));
    EXPECT_EQ(Kind::Picture, kindOf("a.JPG", false));
    EXPECT_EQ(Kind::Music, kindOf("song.flac", false));
    EXPECT_EQ(Kind::Video, kindOf("film.mkv", false));
    EXPECT_EQ(Kind::Archive, kindOf("x.tar.gz", false));
    EXPECT_EQ(Kind::Text, kindOf("New Text Document.txt", false));
    EXPECT_EQ(Kind::Picture, kindOf("scan.TIFF", false));
    EXPECT_EQ(Kind::Music, kindOf("a.oga", false));
    EXPECT_EQ(Kind::Video, kindOf("a.mpeg", false));
    EXPECT_EQ(Kind::Archive, kindOf("a.rar", false));
    EXPECT_EQ(Kind::Text, kindOf("a.yaml", false));
    EXPECT_EQ(Kind::Other, kindOf("thing", false));
    EXPECT_TRUE(hasPicture("photo.jpeg"));
    EXPECT_FALSE(hasPicture("drawing.svg"));
}
