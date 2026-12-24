// title.cpp — 把命令输出实时透传，同时更新终端标题栏（OSC 0）
//
// 作为 title.sh 的等价替换，兼容其用法：
//
//     some_command | ./title "任务名"
//
// 构建：g++ -std=c++17 -O2 -Wall -Wextra -o title main.cpp
//
// 相比 shell 版本的改进：
//   * 更新标题时不再 fork/exec awk、tr 子进程，清洗全部内联完成
//   * 用 std::chrono 精确节流，不依赖 bash 5.0+ 的 EPOCHREALTIME
//   * 用状态机正确剥离 ANSI/CSI/OSC/DCS 序列，而非正则
//   * UTF-8 感知的截断（按码点而非字节）
//   * 像 tee 一样处理 SIGPIPE（stdout 断管时以 141 退出）

#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <csignal>
#include <fcntl.h>
#include <iostream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace {

const char* const VERSION = "title 1.0.0";

struct Config {
    std::string prefix;              // 可选前缀，显示为 "前缀: "
    double interval_ms = 100.0;      // 节流间隔（毫秒）；0 表示每行都更新
    size_t max_len = 120;            // 标题最大码点数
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

// 剥离 ANSI/CSI/OSC/DCS 序列以及所有 C0 控制字符，
// 保留可打印字符和 UTF-8 高位字节。
std::string strip_sequences(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c == 0x1b) {                  // ESC
            ++i;
            if (i >= s.size()) break;     // 行尾孤立 ESC，直接丢弃
            unsigned char c2 = static_cast<unsigned char>(s[i]);
            ++i;
            switch (c2) {
                case '[':                 // CSI：吃参数，直到终结字节（0x40-0x7e）
                    while (i < s.size() && !(s[i] >= 0x40 && s[i] <= 0x7e)) ++i;
                    if (i < s.size()) ++i;
                    break;
                case ']':                 // OSC：直到 BEL(0x07) 或 ST(ESC \)
                    while (i < s.size()) {
                        if (s[i] == 0x07) { ++i; break; }
                        if (s[i] == 0x1b && i + 1 < s.size() && s[i + 1] == 0x5c) { i += 2; break; }
                        ++i;
                    }
                    break;
                case 'P':                 // DCS：直到 BEL 或 ST
                    while (i < s.size()) {
                        if (s[i] == 0x07 || (s[i] == 0x1b && i + 1 < s.size() && s[i + 1] == 0x5c)) { ++i; break; }
                        ++i;
                    }
                    break;
                case '\\':                // ESC \（ST）
                    break;
                default:
                    break;                // 单字符转义序列
            }
            continue;
        }
        if (c >= 0x20) out.push_back(c);  // 保留可打印字符 + 高位字节
        ++i;
    }
    return out;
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

    // 标题输出：优先控制终端 /dev/tty，失败回退 stderr（与原脚本一致）。
    int title_fd = ::open("/dev/tty", O_WRONLY);
    if (title_fd < 0) title_fd = fileno(stderr);

    // 忽略 SIGPIPE：标题 fd 断管不应杀死透传；stdout 断管由我们按 tee 语义处理。
    std::signal(SIGPIPE, SIG_IGN);

    using Clock = std::chrono::steady_clock;
    const auto interval_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::duration<double, std::milli>(cfg.interval_ms));

    // 与原脚本 last_us=0 等价：第一行必定更新标题，之后按间隔节流
    Clock::time_point last_update = Clock::time_point();
    std::string last_title;
    std::string line;

    // 逐字符读取，保证与 tee 透传一致：
    //   * std::string 可容纳 NUL 字节，按原始字节写出（fputs 会在 NUL 处截断）
    //   * 行尾换行符只在真正读到时才输出；输入结尾没有换行符时不补
    while (true) {
        line.clear();
        char c;
        bool got_nl = false;
        while (std::cin.get(c)) {
            if (c == '\n') { got_nl = true; break; }
            line.push_back(c);
        }
        if (line.empty() && !got_nl) break;  // 输入结束且无数据

        // 原样透传
        if (!line.empty()) std::fwrite(line.data(), 1, line.size(), stdout);
        if (got_nl) std::putc('\n', stdout);
        std::fflush(stdout);
        if (std::ferror(stdout)) {
            const int e = errno;
            if (e == EPIPE) return 141;  // stdout 断管，等价于 tee 被 SIGPIPE 终止
            die("stdout 写入失败");
        }

        // 节流更新标题
        auto now = Clock::now();
        if (now - last_update >= interval_ns) {
            last_update = now;
            std::string t = truncate_codepoints(strip_sequences(line), cfg.max_len);
            if (t != last_title) {
                last_title = t;
                const std::string full = cfg.prefix.empty() ? t : cfg.prefix + ": " + t;
                const std::string seq = "\033]0;" + full + "\007";
                ssize_t w = ::write(title_fd, seq.c_str(), seq.size());
                (void)w;  // 标题为尽力而为，写失败不影响透传
            }
        }
    }

    ::close(title_fd);
    return 0;
}
