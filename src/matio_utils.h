#pragma once

#include <matio.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace pymatio {

// HDF5 is built without HDF5_ENABLE_THREADSAFE to avoid single-thread lock overhead;
// serialize MAT7.3 / HDF5 C calls with this mutex while allowing MAT4/MAT5 C I/O
// to run lock-free with the Python GIL released.
inline std::mutex& hdf5_mutex() {
    static std::mutex mtx;
    return mtx;
}

inline bool is_mat73_file(const std::string& path) {
    std::FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        return false;
    }
    char hdr[128] = {};
    size_t n = std::fread(hdr, 1, sizeof(hdr), fp);
    std::fclose(fp);
    if (n >= 4 && std::memcmp(hdr, "\x89HDF", 4) == 0) {
        return true;
    }
    std::string_view sv(hdr, n);
    return sv.find("MATLAB 7.3") != std::string_view::npos;
}

namespace detail {

inline std::string to_format_string(const std::string& v) { return v; }
inline std::string to_format_string(std::string_view v) { return std::string(v); }
inline std::string to_format_string(const char* v) { return v ? std::string(v) : std::string(); }
inline std::string to_format_string(char v) { return std::string(1, v); }
template <typename T, std::enable_if_t<std::is_arithmetic_v<T>, int> = 0>
inline std::string to_format_string(T v) {
    return std::to_string(v);
}

inline void format_append(std::string& out, std::string_view fmt_str) {
    out.append(fmt_str);
}

template <typename First, typename... Rest>
inline void format_append(std::string& out, std::string_view fmt_str, First&& first, Rest&&... rest) {
    size_t open = fmt_str.find('{');
    if (open == std::string_view::npos) {
        out.append(fmt_str);
        return;
    }
    size_t close = fmt_str.find('}', open + 1);
    if (close == std::string_view::npos) {
        out.append(fmt_str);
        return;
    }
    out.append(fmt_str.substr(0, open));
    out.append(to_format_string(std::forward<First>(first)));
    format_append(out, fmt_str.substr(close + 1), std::forward<Rest>(rest)...);
}

}  // namespace detail

template <typename... Args>
inline std::string format_str(std::string_view fmt_str, Args&&... args) {
    std::string out;
    out.reserve(fmt_str.size() + 32);
    detail::format_append(out, fmt_str, std::forward<Args>(args)...);
    return out;
}

struct MatFileDeleter {
    void operator()(mat_t* fp) const noexcept {
        if (fp != nullptr) {
            Mat_Close(fp);
        }
    }
};

struct MatVarDeleter {
    void operator()(matvar_t* var) const noexcept {
        if (var != nullptr) {
            Mat_VarFree(var);
        }
    }
};

using MatFilePtr = std::unique_ptr<mat_t, MatFileDeleter>;
using MatVarPtr = std::unique_ptr<matvar_t, MatVarDeleter>;

struct DebugLogger {
    bool enabled = false;

    explicit DebugLogger(bool flag = false)
        : enabled(flag || std::getenv("PYMATIO_DEBUG") != nullptr) {}

    template <typename... Args>
    void log_indent(int indent, std::string_view fmt_str, Args&&... args) const {
        if (!enabled) {
            return;
        }
        std::string line;
        if (indent > 0) {
            line.assign(static_cast<size_t>(indent), ' ');
        }
        detail::format_append(line, fmt_str, std::forward<Args>(args)...);
        line.push_back('\n');
        std::fwrite(line.data(), 1, line.size(), stdout);
    }

    template <typename... Args>
    void log(std::string_view fmt_str, Args&&... args) const {
        log_indent(0, fmt_str, std::forward<Args>(args)...);
    }
};

inline void append_utf8_codepoint(std::string& out, uint32_t cp) {
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        cp = 0xFFFD;
    }
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

inline std::string latin1_to_utf8(std::string_view input) {
    std::string out;
    out.reserve(input.size() * 2);
    for (unsigned char c : input) {
        append_utf8_codepoint(out, static_cast<uint32_t>(c));
    }
    return out;
}

inline std::string sanitize_utf8(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    size_t i = 0;
    const size_t n = input.size();
    while (i < n) {
        unsigned char b0 = static_cast<unsigned char>(input[i]);
        if (b0 < 0x80) {
            out.push_back(static_cast<char>(b0));
            ++i;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
            unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
            if ((b1 & 0xC0) == 0x80) {
                uint32_t cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F);
                if (cp >= 0x80) {
                    out.push_back(static_cast<char>(b0));
                    out.push_back(static_cast<char>(b1));
                    i += 2;
                    continue;
                }
            }
            append_utf8_codepoint(out, 0xFFFD);
            ++i;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < n) {
            unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
            unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80) {
                uint32_t cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
                if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
                    out.push_back(static_cast<char>(b0));
                    out.push_back(static_cast<char>(b1));
                    out.push_back(static_cast<char>(b2));
                    i += 3;
                    continue;
                }
            }
            append_utf8_codepoint(out, 0xFFFD);
            ++i;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < n) {
            unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
            unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
            unsigned char b3 = static_cast<unsigned char>(input[i + 3]);
            if ((b1 & 0xC0) == 0x80 && (b2 & 0xC0) == 0x80 && (b3 & 0xC0) == 0x80) {
                uint32_t cp = ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F);
                if (cp >= 0x10000 && cp <= 0x10FFFF) {
                    out.push_back(static_cast<char>(b0));
                    out.push_back(static_cast<char>(b1));
                    out.push_back(static_cast<char>(b2));
                    out.push_back(static_cast<char>(b3));
                    i += 4;
                    continue;
                }
            }
            append_utf8_codepoint(out, 0xFFFD);
            ++i;
        } else {
            append_utf8_codepoint(out, 0xFFFD);
            ++i;
        }
    }
    return out;
}

inline std::string utf16_native_to_utf8(std::string_view input) {
    const size_t count = input.size() / sizeof(uint16_t);
    const auto* units = reinterpret_cast<const uint16_t*>(input.data());
    std::string out;
    out.reserve(count * 3);
    for (size_t i = 0; i < count; ++i) {
        uint32_t u = units[i];
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 < count) {
                uint32_t lo = units[i + 1];
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    uint32_t cp = 0x10000 + (((u - 0xD800) << 10) | (lo - 0xDC00));
                    append_utf8_codepoint(out, cp);
                    ++i;
                    continue;
                }
            }
            append_utf8_codepoint(out, 0xFFFD);
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            append_utf8_codepoint(out, 0xFFFD);
        } else {
            append_utf8_codepoint(out, u);
        }
    }
    return out;
}

inline std::string utf32_native_to_utf8(std::string_view input) {
    const size_t count = input.size() / sizeof(uint32_t);
    const auto* units = reinterpret_cast<const uint32_t*>(input.data());
    std::string out;
    out.reserve(count * 4);
    for (size_t i = 0; i < count; ++i) {
        append_utf8_codepoint(out, units[i]);
    }
    return out;
}

inline std::string string_to_utf8(int string_type, std::string_view input) {
    switch (string_type) {
        case MAT_T_UTF8:
            return sanitize_utf8(input);
        case MAT_T_UINT8:
        case MAT_T_INT8:
            return latin1_to_utf8(input);
        case MAT_T_UTF16:
        case MAT_T_UINT16:
        case MAT_T_INT16:
            return utf16_native_to_utf8(input);
        case MAT_T_UTF32:
        case MAT_T_UINT32:
        case MAT_T_INT32:
            return utf32_native_to_utf8(input);
        default:
            throw std::runtime_error("Unsupported string type: " + std::to_string(string_type));
    }
}

inline std::vector<uint16_t> utf8_to_utf16(std::string_view input) {
    std::vector<uint16_t> out;
    out.reserve(input.size());
    size_t i = 0;
    const size_t n = input.size();
    while (i < n) {
        uint32_t cp = 0xFFFD;
        unsigned char b0 = static_cast<unsigned char>(input[i]);
        if (b0 < 0x80) {
            cp = b0;
            ++i;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < n) {
            unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
            cp = ((b0 & 0x1F) << 6) | (b1 & 0x3F);
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < n) {
            unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
            unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
            cp = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F);
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < n) {
            unsigned char b1 = static_cast<unsigned char>(input[i + 1]);
            unsigned char b2 = static_cast<unsigned char>(input[i + 2]);
            unsigned char b3 = static_cast<unsigned char>(input[i + 3]);
            cp = ((b0 & 0x07) << 18) | ((b1 & 0x3F) << 12) | ((b2 & 0x3F) << 6) | (b3 & 0x3F);
            i += 4;
        } else {
            ++i;
        }

        if (cp <= 0xFFFF) {
            out.push_back(static_cast<uint16_t>(cp));
        } else if (cp <= 0x10FFFF) {
            cp -= 0x10000;
            out.push_back(static_cast<uint16_t>(0xD800 | (cp >> 10)));
            out.push_back(static_cast<uint16_t>(0xDC00 | (cp & 0x3FF)));
        } else {
            out.push_back(0xFFFD);
        }
    }
    return out;
}

}  // namespace pymatio
