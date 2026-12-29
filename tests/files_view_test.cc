#include "../src/files_view.h"
#include <cstdlib>
#include <gtest/gtest.h>
#include <vector>

using namespace files;

namespace {
struct E {
    std::string name;
    bool dir = false;
    int64_t size = 0, mtime = 0;
    [[nodiscard]] bool folder() const { return dir; }
};
std::string sorted(std::vector<E> v, Sort s) {
    std::sort(v.begin(), v.end(), [&](const E& a, const E& b) { return before(a, b, s); });
    std::string out;
    for (const auto& e : v) out += e.name + " ";
    return out;
}
}  // namespace

TEST(FilesView, NamesAsPeopleSortThem) {
    EXPECT_LT(compareNames("file 2", "File 10"), 0);
    EXPECT_LT(compareNames("a", "B"), 0);
    EXPECT_LT(compareNames("a", "a1"), 0);
    EXPECT_LT(compareNames("가", "나"), 0);
    EXPECT_LT(compareNames("z", "가"), 0);
    EXPECT_EQ(0, compareNames("x 07", "x 07"));
    EXPECT_NE(0, compareNames("x 07", "x 7"));
    EXPECT_EQ(-compareNames("x 7", "x 07"), compareNames("x 07", "x 7"));
    EXPECT_NE(0, compareNames("A", "a"));
    EXPECT_LT(compareNames("99999999999999999999998", "99999999999999999999999"), 0);
}

TEST(FilesView, FoldersFirstAlways) {
    const std::vector<E> v{{"b", false, 5, 30}, {"a", false, 9, 10}, {"z", true, 0, 20}, {"y", true, 0, 40}, {"c", false, 5, 50}};
    EXPECT_EQ("y z a b c ", sorted(v, {SortBy::Name, false}));
    EXPECT_EQ("z y c b a ", sorted(v, {SortBy::Name, true}));
    EXPECT_EQ("y z b c a ", sorted(v, {SortBy::Size, false}));
    EXPECT_EQ("y z a b c ", sorted(v, {SortBy::Size, true}));
    EXPECT_EQ("z y a b c ", sorted(v, {SortBy::Date, false}));
    EXPECT_EQ("y z c b a ", sorted(v, {SortBy::Date, true}));
}

TEST(FilesView, HeadingsAndWhatsRemembered) {
    Sort s;
    s = clicked(s, SortBy::Name);
    EXPECT_TRUE(s.down);
    s = clicked(s, SortBy::Date);
    EXPECT_EQ("date down", sortText(s));
    s = clicked(s, SortBy::Date);
    EXPECT_EQ("date", sortText(s));
    for (const char* t : {"name", "name down", "size", "size down", "date", "date down"}) EXPECT_EQ(t, sortText(sortOf(t)));
    for (const char* t : {"", "nonsense", " ", "down"}) EXPECT_EQ("name", sortText(sortOf(t))) << t;
}

TEST(FilesView, Filter) {
    EXPECT_TRUE(matches("Holiday Photo.JPG", "photo"));
    EXPECT_TRUE(matches("Holiday Photo.JPG", "jpg hol"));
    EXPECT_FALSE(matches("Holiday Photo.JPG", "photo png"));
    EXPECT_TRUE(matches("휴가 사진.jpg", "사진"));
    EXPECT_TRUE(matches("a", ""));
    EXPECT_TRUE(matches("a", "  "));
}

TEST(FilesView, Date) {
    ::setenv("TZ", "UTC", 1);
    ::tzset();
    EXPECT_EQ("2026-12-16 05:05", date(1797397500));
    EXPECT_EQ("", date(0));
}

TEST(FilesView, PathsAsTheyreTyped) {
    auto typed = [](const char* t, const char* at = "/home/a/Music") { return typedPath(t, "/home/a", at); };
    EXPECT_EQ("/tmp", typed("/tmp/"));
    EXPECT_EQ("/home/a", typed("~"));
    EXPECT_EQ("/home/a/My files", typed("  ~//My files/ "));
    EXPECT_EQ("/home/a/Music/old", typed("old"));
    EXPECT_EQ("/home/a/old", typed("old", "trash:"));
    EXPECT_EQ("/home/a/Pictures", typed("../Pictures/."));
    EXPECT_EQ("/", typed("/../.."));
    EXPECT_EQ("/", typed("/"));
    EXPECT_EQ("/home/a/Music/~x", typed("~x"));
    EXPECT_EQ("/home/a/Music/...", typed("..."));
    EXPECT_EQ("", typed("  "));
    EXPECT_EQ("", typed(""));
}
