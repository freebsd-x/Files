#include "../src/files_view.h"
#include "xkit/files_spoken.h"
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
    EXPECT_LT(compareNames("cafe\u0301 1", "café 2"), 0);           // (one from a Mac beside one typed here)
    EXPECT_LT(compareNames("café 2", "cafe\u0301 10"), 0);
    EXPECT_LT(compareNames("cafz", "cafe\u0301"), 0);
    EXPECT_NE(0, compareNames("café", "cafe\u0301"));              // two files, both shown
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
    EXPECT_TRUE(matches("Cafe\u0301 Vie\u0323\u0302t.txt", "việt café"));    // (from a Mac)
    EXPECT_TRUE(matches("CAFÉ Отчёт.pdf", "café отчёт"));
    EXPECT_TRUE(matches("café.pdf", "CAFÉ"));
    EXPECT_TRUE(matches("\u1112\u1172\u1100\u1161 \u1109\u1161\u110C\u1175\u11AB.jpg", "사진"));   // (from a Mac)
    EXPECT_TRUE(matches("a", ""));
    EXPECT_TRUE(matches("a", "  "));
}

TEST(FilesView, Date) {
    ::setenv("TZ", "UTC", 1);
    ::tzset();
    EXPECT_EQ("2026-12-16 05:05", date(1797397500));
    EXPECT_EQ("", date(0));
}

TEST(FilesView, SharedFoldersByTheirAddress) {
    using P = std::pair<std::string, std::string>;
    EXPECT_EQ((P{"PC", "My files"}), typedShare(" \\\\PC\\My files\\old "));
    EXPECT_EQ((P{"192.168.0.12", "사진"}), typedShare("\\\\192.168.0.12\\사진"));
    EXPECT_EQ((P{"PC", ""}), typedShare("\\\\PC"));
    EXPECT_EQ((P{"nas.local", "My files"}), typedShare("SMB://me@nas.local/My%20files/"));
    EXPECT_EQ((P{"nas", "100%"}), typedShare("smb://nas/100%"));
    EXPECT_FALSE(typedShare("\\\\"));
    EXPECT_FALSE(typedShare("smb://"));
    EXPECT_FALSE(typedShare("/tmp"));
    EXPECT_FALSE(typedShare("//tmp"));
    const std::vector<std::string> here{"tmp", "home"};
    EXPECT_EQ((P{"PC", "사진"}), typedShare("//PC/사진/old", &here));
    for (const char* not_one : {"//tmp/a", "//home/me", "//PC", "//PC/", "///PC/a", "/PC/a"}) EXPECT_FALSE(typedShare(not_one, &here)) << not_one;
    EXPECT_FALSE(typedShare("a\\b"));
    EXPECT_FALSE(typedShare(""));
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

TEST(FilesView, SizesRoundedToTheNextUnit) {
    EXPECT_EQ("0 bytes", files::size(0));
    EXPECT_EQ("1 byte", files::size(1));
    EXPECT_EQ("999 bytes", files::size(999));
    EXPECT_EQ("1.0 KB", files::size(1000));
    EXPECT_EQ("100 KB", files::size(99960));
    EXPECT_EQ("999 KB", files::size(999400));
    EXPECT_EQ("1.0 MB", files::size(999950));
    EXPECT_EQ("2000 TB", files::size(2000000000000000));
}

// What the desktop says of a job, in another language, whatever is in it.
TEST(FilesView, SentencesInTheDesktopsLanguage) {
    auto ko = [](std::string_view s) -> std::string {
        if (s == "{0} items moved.") return "항목 {0}개를 옮겼습니다.";
        if (s == "{0} items couldn't be copied. “{1}”:") return "“{1}” 등 항목 {0}개를 복사하지 못했습니다.";
        if (s == "“{0}” couldn't be moved.") return "“{0}”을(를) 옮기지 못했습니다.";
        if (s == "There isn't enough room.") return "공간이 부족합니다.";
        if (s == "Stopped.") return "중지했습니다.";
        if (s == "{0} bytes") return "{0}바이트";
        return std::string(s);
    };
    EXPECT_EQ("항목 3개를 옮겼습니다.", spoken("3 items moved.", ko));
    EXPECT_EQ("항목 3개를 옮겼습니다. “a. b”을(를) 옮기지 못했습니다. 공간이 부족합니다.", spoken("3 items moved. “a. b” couldn't be moved. There isn't enough room.", ko));
    EXPECT_EQ("“{0} x” 등 항목 12개를 복사하지 못했습니다. 공간이 부족합니다.", spoken("12 items couldn't be copied. “{0} x”: There isn't enough room.", ko));
    EXPECT_EQ("항목 2개를 옮겼습니다. 중지했습니다.", spoken("2 items moved. Stopped.", ko));
    EXPECT_EQ("12바이트", spoken("12 bytes", ko));
    // Of an archive (archive_ops.cc): every part of it, and none left in English.
    auto marked = [](std::string_view t) { return "<" + std::string(t) + ">"; };
    auto known = [&](std::string_view t) -> std::string {
        for (const char* k : {"“{0}” couldn't be extracted.", "It needs a password.", "Extracted {0} items.", "Packed.",
                              "“{0}” was left out.", "{0} files were left out, “{1}” first.", "It isn't an ordinary file.",
                              "Stopped.", "Nothing was packed."}) if (t == k) return marked(t);
        return std::string(t);
    };
    EXPECT_EQ("<“a.zip” couldn't be extracted.> <It needs a password.>", spoken("“a.zip” couldn't be extracted. It needs a password.", known));
    EXPECT_EQ("<Extracted 12 items.> <3 files were left out, “b c” first.> <It isn't an ordinary file.>",
              spoken("Extracted 12 items. 3 files were left out, “b c” first. It isn't an ordinary file.", known));
    EXPECT_EQ("<Packed.> <“d” was left out.> <It isn't an ordinary file.>", spoken("Packed. “d” was left out. It isn't an ordinary file.", known));
    EXPECT_EQ("<Stopped.> <Nothing was packed.>", spoken("Stopped. Nothing was packed.", known));
    EXPECT_EQ("Something else.", spoken("Something else.", ko));
    EXPECT_EQ("some items moved.", spoken("some items moved.", ko));
    EXPECT_EQ("", spoken("", ko));
}
