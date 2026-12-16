#pragma once

// What the Files app asks the desktop for (protocol/files.h): it can't open anything
// by its path itself. Paths and lists go through shared memory, whole.

#include "xkit/application.h"
#include "xkit/xbus_client.h"
#include "shared/protocol.h"
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace files {

using fbx::shared::FilesOpcode;
using fbx::shared::FilesVerb;

struct Entry {
    std::string name, path, origin;        // (the last two: in the Trash)
    uint8_t     kind = 0;                  // 0 file, 1 folder, 2 something else
    int64_t     size = 0, mtime = 0;       // (in the Trash: when it was put there)
    [[nodiscard]] bool folder() const noexcept { return kind == 1; }
};

struct Reply {
    int         error = 0;
    std::string text;
    uint32_t    count = 0, job = 0;
    std::string data;                      // what came in shared memory
};

// A list of texts, each ended by a NUL, in shared memory.
inline fbx::xserver::UniqueFd memory(const std::vector<std::string>& texts) {
    std::string all;
    for (const auto& t : texts) all.append(t.c_str(), t.size() + 1);
    fbx::xserver::UniqueFd fd(::shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600));
    if (!fd.isValid() || ::ftruncate(fd.get(), static_cast<off_t>(all.size())) != 0 ||
        ::pwrite(fd.get(), all.data(), all.size(), 0) != static_cast<ssize_t>(all.size())) return {};
    return fd;
}

inline std::string contents(int fd) {
    struct stat st{};
    if (fd < 0 || ::fstat(fd, &st) != 0 || st.st_size <= 0) return {};
    std::string out(static_cast<size_t>(st.st_size), '\0');
    for (size_t at = 0; at < out.size();) {
        const ssize_t n = ::pread(fd, out.data() + at, out.size() - at, static_cast<off_t>(at));
        if (n <= 0) return {};
        at += static_cast<size_t>(n);
    }
    return out;
}

inline std::vector<std::string> texts(const std::string& data) {
    std::vector<std::string> out;
    for (size_t at = 0; at < data.size();) {
        const size_t end = data.find('\0', at);
        if (end == std::string::npos) break;
        out.push_back(data.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

inline std::vector<Entry> entries(const std::string& data) {
    std::vector<Entry> out;
    for (size_t at = 0; at + sizeof(fbx::shared::FilesEntry) <= data.size();) {
        fbx::shared::FilesEntry rec{};
        std::memcpy(&rec, data.data() + at, sizeof(rec));
        at += sizeof(rec);
        Entry e;
        e.kind = rec.kind_;
        e.size = rec.size_;
        e.mtime = rec.mtime_;
        for (std::string* s : {&e.name, &e.path, &e.origin}) {
            const size_t end = data.find('\0', at);
            if (end == std::string::npos) return out;
            *s = data.substr(at, end - at);
            at = end + 1;
        }
        out.push_back(std::move(e));
    }
    return out;
}

template <typename T>
void call(FilesOpcode op, const T& payload, const std::vector<std::string>& with, std::function<void(Reply)> then) {
    auto* bus = fbx::xkit::XApplication::getBus();
    if (!bus) return;
    std::optional<fbx::xserver::UniqueFd> fd;
    if (!with.empty()) fd = memory(with);
    bus->Call("com.freebsdx.Files", static_cast<uint32_t>(op), {reinterpret_cast<const uint8_t*>(&payload), sizeof(payload)},
              [then = std::move(then)](const fbx::shared::XBusMessage& m) {
                  fbx::shared::FilesReply r{};
                  std::memcpy(&r, m.payload_, sizeof(r));
                  r.text_[sizeof(r.text_) - 1] = '\0';
                  const auto got = fbx::xkit::XApplication::getBus()->takeIncomingFd();
                  if (then) then({r.error_, r.text_, r.count_, r.job_, contents(got.get())});
              }, std::move(fd));
}
inline void call(FilesOpcode op, const std::vector<std::string>& with, std::function<void(Reply)> then) {
    call(op, uint32_t{0}, with, std::move(then));
}

// A name as it can be shown: bytes that aren't text, and what would break its line, as "�".
inline std::string shown(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        size_t n = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 0;
        bool good = n != 0 && i + n <= s.size() && c >= 0x20 && c != 0x7f && c != 0xC0 && c != 0xC1;
        for (size_t k = 1; good && k < n; ++k) good = (static_cast<unsigned char>(s[i + k]) & 0xC0) == 0x80;
        if (good) out += s.substr(i, n);
        else { out += "\xEF\xBF\xBD"; n = 1; }
        i += n;
    }
    return out;
}

inline std::string size(uint64_t bytes) {
    static const char* unit[] = {"bytes", "KB", "MB", "GB", "TB"};
    double v = static_cast<double>(bytes);
    int u = 0;
    while (v >= 1000 && u < 4) { v /= 1000; ++u; }
    char out[32];
    std::snprintf(out, sizeof(out), u == 0 || v >= 100 ? "%.0f %s" : "%.1f %s", v, unit[u]);
    return out;
}

}  // namespace files
