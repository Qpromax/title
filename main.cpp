// title.cpp — 把命令输出实时透传，同时更新终端标题栏（OSC 0）
//
//
//     some_command | ./title
//
// 构建：g++ -std=c++17 -O2 -o title main.cpp
//
//

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {

const char* const VERSION = "title 0.1.1";

struct Config {
    std::string prefix;              // 可选前缀，显示为 "前缀: "
    double interval_ms = 100.0;      // 节流间隔（毫秒）；0 表示每行都更新
    size_t max_len = 120;            // 标题最大码点数
    bool title = true;               // false: 不更新标题（--no-title）
    int title_fd = -1;               // -1: 自动选择；>=0: 显式 fd
    bool help = false;
    bool version = false;
};

[[noreturn]] void die(const std::string& msg) {
    std::fprintf(stderr, "title: %s\n", msg.c_str());
    std::exit(1);
}

// 数字解析（C++17 from_chars，不抛异常）。要求完整匹配整串。
template <typename T>
bool parse_number(std::string_view s, T& out) {
    auto res = std::from_chars(s.data(), s.data() + s.size(), out);
    return res.ec == std::errc{} && res.ptr == s.data() + s.size();
}

// 按码点截断（UTF-8 感知）。max==0 返回空串。
// 按 UTF-8 前导字节判断序列长度；非法前导字节按单字节处理。
std::string truncate_codepoints(std::string_view s, size_t max) {
    if (max == 0) return {};
    size_t count = 0, i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        size_t len;
        if      (c < 0xc0) len = 1;          // ASCII 与续延字节（10xxxxxx）
        else if (c < 0xe0) len = 2;          // 110xxxxx
        else if (c < 0xf0) len = 3;          // 1110xxxx
        else if (c < 0xf8) len = 4;          // 11110xxx
        else if (c < 0xfc) len = 5;          // 11111xxx
        else               len = 1;          // 非法前导字节
        if (len > s.size() - i) len = s.size() - i;  // 防御截断的残序列
        if (count + 1 > max) break;
        ++count;
        i += len;
    }
    return std::string(s.data(), i);
}

// 增量清洗当前标题行：剥离 ANSI/CSI/OSC/DCS 序列以及 C0 控制字符（含 DEL），
// 保留可打印字符和 UTF-8 高位字节。状态跨 read() 分块保持，换行时由调用方 reset()。
// 可见文本按字节封顶：max 个码点最多需要 max*4 字节，避免超长无换行行无限占内存。
class TitleCleaner {
public:
    explicit TitleCleaner(size_t max_codepoints) : max_codepoints_(max_codepoints) {
        const size_t max_bytes = static_cast<size_t>(-1);
        byte_cap_ = max_codepoints > (max_bytes - 16) / 4
                        ? max_bytes
                        : max_codepoints * 4 + 16;
    }

    void reset() {
        state_ = State::Normal;
        text_.clear();
    }

    void feed(char ch) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c == 0x18 || c == 0x1a) {     // CAN/SUB：终止任意控制序列
            state_ = State::Normal;
            return;
        }
        switch (state_) {
            case State::Normal:
                if (c == 0x1b) state_ = State::Esc;
                else append_visible(c);
                break;
            case State::Esc:              // ESC x：单字符转义、CSI、OSC 或 DCS
                if (c == 0x1b) state_ = State::Esc;
                else if (c == '[') state_ = State::Csi;
                else if (c == ']') state_ = State::Osc;
                else if (c == 'P' || c == 'X' || c == '^' || c == '_') state_ = State::String;
                else state_ = State::Normal;
                break;
            case State::Csi:              // 参数直到终结字节（0x40-0x7e）
                if (c == 0x1b) state_ = State::Esc;
                else if (c >= 0x40 && c <= 0x7e) state_ = State::Normal;
                break;
            case State::Osc:              // 直到 BEL(0x07) 或 ST(ESC \)
                if (c == 0x07) state_ = State::Normal;
                else if (c == 0x1b) state_ = State::Esc;
                break;
            case State::String:           // DCS/SOS/PM/APC：直到 ST(ESC \)
                if (c == 0x1b) state_ = State::Esc;
                break;
        }
    }

    std::string result() const {
        return truncate_codepoints(text_, max_codepoints_);
    }

private:
    enum class State { Normal, Esc, Csi, Osc, String };

    void append_visible(unsigned char c) {
        if (c < 0x20 || c == 0x7f) return;
        if (text_.size() >= byte_cap_) return;
        text_.push_back(static_cast<char>(c));
    }

    State state_ = State::Normal;
    size_t max_codepoints_;
    size_t byte_cap_;
    std::string text_;
};

// 跟踪已经透传到终端的字节流处于何种解析状态。
// 只有回到 ground（不在 ESC/CSI/OSC/DCS 等序列中）且没有半个 UTF-8 字符时，
// 才能安全地插入标题 OSC；否则会把远端 zsh/zle 的光标控制序列截断，
// 导致历史补全、重绘时文字叠在一起。
class OutputState {
public:
    void feed(unsigned char c) {
        if (c == 0x18 || c == 0x1a) {       // CAN/SUB：终止任意控制序列
            state_ = State::Normal;
            utf8_need_ = 0;
            return;
        }
        switch (state_) {
            case State::Normal:
                if (c == 0x1b) {
                    state_ = State::Esc;
                    utf8_need_ = 0;
                } else {
                    update_utf8(c);
                }
                break;
            case State::Esc:
                if (c == 0x1b) state_ = State::Esc;
                else if (c == '[') state_ = State::Csi;
                else if (c == ']') state_ = State::Osc;
                else if (c == 'P' || c == 'X' || c == '^' || c == '_') state_ = State::String;
                else state_ = State::Normal;
                break;
            case State::Csi:
                if (c == 0x1b) state_ = State::Esc;
                else if (c >= 0x40 && c <= 0x7e) state_ = State::Normal;
                break;
            case State::Osc:
                if (c == 0x07) state_ = State::Normal;   // BEL
                else if (c == 0x1b) state_ = State::Esc; // ESC 可能开始 ST
                break;
            case State::String:
                if (c == 0x1b) state_ = State::Esc;
                break;
        }
    }

    bool safe() const {
        return state_ == State::Normal && utf8_need_ == 0;
    }

private:
    enum class State { Normal, Esc, Csi, Osc, String };

    void update_utf8(unsigned char c) {
        if (utf8_need_ > 0) {
            if ((c & 0xc0) == 0x80) { --utf8_need_; return; }
            utf8_need_ = 0;             // 非法续接字节：按新字符处理
        }
        if (c < 0x80) return;
        if (c >= 0xc2 && c <= 0xdf) utf8_need_ = 1;
        else if (c >= 0xe0 && c <= 0xef) utf8_need_ = 2;
        else if (c >= 0xf0 && c <= 0xf4) utf8_need_ = 3;
        else utf8_need_ = 0;            // 非法前导字节/孤立续接字节
    }

    State state_ = State::Normal;
    unsigned char utf8_need_ = 0;
};

// 即时透传：把一段数据完整写到 stdout。0=成功，141=断管，1=其他错误。
int write_stdout(const char* data, size_t len) {
    while (len > 0) {
        const ssize_t n = ::write(STDOUT_FILENO, data, len);
        if (n > 0) {
            data += n;
            len -= static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return (n < 0 && errno == EPIPE) ? 141 : 1;
    }
    return 0;
}

// 标题写入是尽力而为：EAGAIN/EPIPE 或其他错误都直接丢弃，不能影响透传。
void write_title(int fd, const std::string& seq) {
    const char* p = seq.data();
    size_t left = seq.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n > 0) {
            p += n;
            left -= static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return;
    }
}

void print_help() {
    std::fputs(
        "Usage: title [OPTIONS] [PREFIX]\n"
        "  透传 stdout，同时把最近一行输出写入终端标题栏（OSC 0）。\n"
        "\n"
        "  some_command | title \"任务名\"\n"
        "\n"
        "Options:\n"
        "  -p, --prefix=PREFIX   标题前缀（显示为 \"前缀: \"）\n"
        "  -i, --interval=MS     节流间隔（毫秒），默认 100；0 表示每行都更新\n"
        "  -l, --max-length=N    标题最大码点数，默认 120\n"
        "      --title-fd=N      标题写入文件描述符 N（1=stdout，2=stderr）；\n"
        "                        默认自动：stdout 为终端时写 stdout，否则 stderr\n"
        "                        为终端时写 stderr，否则写 /dev/tty\n"
        "      --no-title        不输出标题序列，只透传数据\n"
        "  -h, --help            显示本帮助\n"
        "  -V, --version         显示版本\n",
        stdout);
}

int parse_args(int argc, char** argv, Config& cfg) {
    bool prefix_set = false;
    auto set_prefix = [&](const std::string& v) {
        if (prefix_set) { die("prefix 重复指定"); return false; }
        cfg.prefix = v;
        prefix_set = true;
        return true;
    };

    for (int i = 1; i < argc; ++i) {
        std::string_view a(argv[i]);
        if (a == "-h" || a == "--help") { cfg.help = true; continue; }
        if (a == "-V" || a == "--version") { cfg.version = true; continue; }

        if (a == "-p" || a == "--prefix") {
            if (i + 1 >= argc) die("--prefix 需要参数");
            if (!set_prefix(argv[++i])) return 1;
            continue;
        }
        if (a.rfind("--prefix=", 0) == 0) {
            if (!set_prefix(std::string(a.substr(9)))) return 1;
            continue;
        }
        if (a == "-i" || a == "--interval") {
            if (i + 1 >= argc) die("--interval 需要参数");
            double v;
            if (!parse_number(argv[++i], v)) die("无效的 --interval");
            cfg.interval_ms = v;
            continue;
        }
        if (a.rfind("--interval=", 0) == 0) {
            double v;
            if (!parse_number(a.substr(11), v)) die("无效的 --interval");
            cfg.interval_ms = v;
            continue;
        }
        if (a == "-l" || a == "--max-length") {
            if (i + 1 >= argc) die("--max-length 需要参数");
            size_t v;
            if (!parse_number(argv[++i], v)) die("无效的 --max-length");
            cfg.max_len = v;
            continue;
        }
        if (a.rfind("--max-length=", 0) == 0) {
            size_t v;
            if (!parse_number(a.substr(13), v)) die("无效的 --max-length");
            cfg.max_len = v;
            continue;
        }
        if (a == "--no-title") {
            cfg.title = false;
            continue;
        }
        if (a == "--title-fd") {
            if (i + 1 >= argc) die("--title-fd 需要参数");
            int v;
            if (!parse_number(argv[++i], v) || v < 0) die("无效的 --title-fd");
            cfg.title_fd = v;
            continue;
        }
        if (a.rfind("--title-fd=", 0) == 0) {
            int v;
            if (!parse_number(a.substr(11), v) || v < 0) die("无效的 --title-fd");
            cfg.title_fd = v;
            continue;
        }

        if (a.empty()) continue;
        if (a[0] == '-') {
            std::fprintf(stderr, "title: 未知选项: %s\n", a.data());
            return 1;
        }
        // 位置参数即前缀（兼容 title.sh 的 $1）
        return set_prefix(std::string(a)) ? 0 : 1;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    Config cfg;
    if (parse_args(argc, argv, cfg) != 0) return 1;
    if (cfg.help) { print_help(); return 0; }
    if (cfg.version) { std::puts(VERSION); return 0; }
    if (cfg.interval_ms < 0) { die("--interval 不能为负"); }

    // 标题输出目标：显式 fd 优先；否则写到承载输出的终端。
    // 在 SSH/远程桌面转发场景中 /dev/tty 可能不是用户看到的终端，甚至没有
    // 读取方：写满 pty 缓冲区后 write() 会阻塞，整个透传随之停住。
    // 因此 stdout 是终端时直接写 stdout（与数据同一条流，也保证能到达远端），
    // 私有打开的 /dev/tty 使用 O_NONBLOCK，无人读取时宁可丢标题。
    int title_fd = -1;
    bool own_title_fd = false;
    if (cfg.title) {
        if (cfg.title_fd >= 0) {
            title_fd = cfg.title_fd;
        } else if (isatty(STDOUT_FILENO)) {
            title_fd = STDOUT_FILENO;
        } else if (isatty(STDERR_FILENO)) {
            title_fd = STDERR_FILENO;
        } else {
            int fd = ::open("/dev/tty", O_WRONLY | O_NOCTTY | O_NONBLOCK);
            if (fd >= 0) {
                title_fd = fd;
                own_title_fd = true;
            }
        }
    }

    // 忽略 SIGPIPE：标题 fd 断管不应杀死透传；stdout 断管由我们按 tee 语义处理。
    std::signal(SIGPIPE, SIG_IGN);

    using Clock = std::chrono::steady_clock;
    const auto interval_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double, std::milli>(cfg.interval_ms));

    // 与原脚本 last_us=0 等价：第一行必定更新标题，之后按间隔节流
    Clock::time_point last_update = Clock::time_point();
    std::string last_title;
    bool have_candidate = false;
    TitleCleaner cleaner(cfg.max_len);
    OutputState output_state;
    std::string pending_title;
    bool title_pending = false;

    // 标题序列只能在输出流的安全边界插入：否则会截断远端输出的
    // CSI/OSC 序列或 UTF-8 字符。不安全时保留 pending，等下一块数据后再试。
    auto flush_title = [&](bool force) {
        if (title_fd < 0 || !title_pending) return;
        if (!output_state.safe()) return;
        const auto now = Clock::now();
        if (!force && now - last_update < interval_ns) return;
        last_update = now;
        title_pending = false;
        if (pending_title == last_title) return;
        last_title = pending_title;
        const std::string full = cfg.prefix.empty() ? pending_title : cfg.prefix + ": " + pending_title;
        const std::string seq = "\033]0;" + full + "\007";
        write_title(title_fd, seq);
    };

    // 即时透传：read() 到多少就立刻 write() 多少，绝不等换行符。
    // 标题仍按完整行、按间隔节流；输入结束时再补写一次最后一行（即使没有换行）。
    char buf[65536];
    bool line_pending = false;
    for (;;) {
        ssize_t n;
        do { n = ::read(STDIN_FILENO, buf, sizeof buf); } while (n < 0 && errno == EINTR);
        if (n < 0) die("stdin 读取失败");
        if (n == 0) break;

        const int rc = write_stdout(buf, static_cast<size_t>(n));
        if (rc == 141) return 141;     // stdout 断管，等价于 tee 被 SIGPIPE 终止
        if (rc != 0) die("stdout 写入失败");

        for (ssize_t i = 0; i < n; ++i) {
            output_state.feed(static_cast<unsigned char>(buf[i]));
            if (buf[i] == '\n') {
                pending_title = cleaner.result();
                have_candidate = true;
                title_pending = true;
                cleaner.reset();
                line_pending = false;
            } else {
                cleaner.feed(buf[i]);
                line_pending = true;
            }
        }
        flush_title(false);
    }

    if (line_pending) {
        pending_title = cleaner.result();
        have_candidate = true;
        title_pending = true;
    }
    if (have_candidate) flush_title(true);

    if (own_title_fd) ::close(title_fd);
    return 0;
}
