// SPDX-License-Identifier: MIT
/*
 * mmio_guard_test.cpp — F1（高半区 bad-PA / 宿主 MMIO 无 abort 兜底）回归测试。
 *
 * 用 TCG（`-M virt,gic-version=3`）跑 xlt/tests/fixtures/p2/mmio_guard 的 ELF，得到
 * oracle stdout；xlt（`-M xlt -accel xlt`）必须逐字节相同。串口上的每一行
 * `mmio-guard:<case>:<ok|fault|bad>` 是一次访存契约的判定，`mmio-guard:done` 收尾。
 *
 * 未修复时 xlt 会在 `M1-high-read` 处 `xlt: guest MMIO read failed` + exit 70（t290 的 F1）。
 * 这是**已知**失败，用环境变量显式登记：
 *
 *     XFAIL_MMIO_GUARD=1   # 允许“F1 未修复”这一次失败，测试按 XFAIL 通过
 *
 * 修复后去掉这个变量即可把测试转正；若开着 XFAIL 却通过，测试打印 XPASS 并正常返回，
 * 提示删掉登记。
 *
 * 环境变量：
 *   XLT_ROOT       xlt 目录（run_tests.sh 导出的就是它；缺省 "."，即 cwd 下含 build/ 与 tests/）
 *   XLT_TCG_QEMU   TCG qemu-system-aarch64（默认 /home/lshan/xlt/qemu-8.2.2-build/...）
 *   XLT_XLT_QEMU   xlt qemu-system-aarch64（默认 /home/lshan/xlt/qemu-8.2.2-xlt-build/...）
 *   XFAIL_MMIO_GUARD  见上
 *
 * 缺少 QEMU 时测试打印 SKIP 并返回 0：fixture 测试依赖宿主上的两个 QEMU 构建。
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace
{

constexpr const char *kTag = "mmio-guard:";
constexpr const char *kDefaultTcg = "/home/lshan/xlt/qemu-8.2.2-build/qemu-system-aarch64";
constexpr const char *kDefaultXlt = "/home/lshan/xlt/qemu-8.2.2-xlt-build/qemu-system-aarch64";

struct Expectation
{
    const char *name;
    const char *verdict;
};

/* oracle 的完整期望序列：顺序固定，`done` 必须是最后一条。 */
const Expectation kExpected[] = {
    {"M4-ram", "ok"},
    {"M3-pl011", "ok"},
    {"M3-gicd", "ok"},
    {"M3-gicr", "ok"},
    {"M3-gicr-waker", "ok"},
    {"M3-fwcfg", "ok"},
    {"M3-pl011-mmu", "ok"},
    {"M6-unmapped-read", "fault"},
    {"M6-unmapped-write", "fault"},
    {"M1-high-read", "fault"},
    {"M1-high-write", "fault"},
    {"done", "ok"},
};

struct RunResult
{
    int rc;
    std::string out;
    std::string err;
};

std::string shell_quote(const std::string &text)
{
    std::string quoted = "'";
    for (char c : text) {
        if (c == '\'') {
            quoted += "'\\''";
        } else {
            quoted += c;
        }
    }
    quoted += '\'';
    return quoted;
}

bool is_executable(const std::string &path)
{
    struct stat st;
    return ::stat(path.c_str(), &st) == 0 && (st.st_mode & S_IXUSR) != 0;
}

bool file_exists(const std::string &path)
{
    struct stat st;
    return ::stat(path.c_str(), &st) == 0;
}

std::string read_file(const std::string &path)
{
    std::string data;
    if (FILE *file = std::fopen(path.c_str(), "rb")) {
        char buffer[4096];
        size_t got;
        while ((got = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
            data.append(buffer, got);
        }
        std::fclose(file);
    }
    return data;
}

std::string make_temp(const char *tag)
{
    char path[] = "/tmp/xlt-mmio-guard-XXXXXX";
    int fd = ::mkstemp(path);
    if (fd >= 0) {
        ::close(fd);
    }
    (void)tag;
    return path;
}

/* 跑一条命令，stdout/stderr 落临时文件；返回退出码（超时/信号统一成 124/128+sig）。 */
RunResult run(const std::string &command)
{
    RunResult result{-1, {}, {}};
    const std::string out_path = make_temp("out");
    const std::string err_path = make_temp("err");
    const std::string full = command + " >" + shell_quote(out_path) + " 2>" + shell_quote(err_path);
    int status = std::system(full.c_str());
    if (status == -1) {
        result.rc = -1;
    } else if (WIFEXITED(status)) {
        result.rc = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        result.rc = 128 + WTERMSIG(status);
    }
    result.out = read_file(out_path);
    result.err = read_file(err_path);
    ::unlink(out_path.c_str());
    ::unlink(err_path.c_str());
    return result;
}

std::vector<std::string> split_lines(const std::string &text)
{
    std::vector<std::string> lines;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find('\n', start);
        if (end == std::string::npos) {
            if (start < text.size()) {
                lines.push_back(text.substr(start));
            }
            break;
        }
        lines.push_back(text.substr(start, end - start));
        start = end + 1;
    }
    return lines;
}

struct CaseLine
{
    std::string name;
    std::string verdict;
};

/* 只收集 `mmio-guard:` 行；串口上的干扰字符（PL011 回显 'G'）忽略。 */
std::vector<CaseLine> parse_cases(const std::string &out)
{
    std::vector<CaseLine> cases;
    for (const std::string &line : split_lines(out)) {
        if (line.rfind(kTag, 0) != 0) {
            continue;
        }
        const std::string rest = line.substr(std::strlen(kTag));
        const size_t colon = rest.rfind(':');
        if (colon == std::string::npos) {
            cases.push_back({rest, ""});
            continue;
        }
        cases.push_back({rest.substr(0, colon), rest.substr(colon + 1)});
    }
    return cases;
}

void print_cases(const std::vector<CaseLine> &cases)
{
    for (const CaseLine &line : cases) {
        std::fprintf(stderr, "    %s%s:%s\n", kTag, line.name.c_str(), line.verdict.c_str());
    }
}

bool check_oracle(const std::string &out)
{
    const std::vector<CaseLine> cases = parse_cases(out);
    bool ok = cases.size() == sizeof(kExpected) / sizeof(kExpected[0]);
    if (!ok) {
        std::fprintf(stderr, "mmio_guard_test: TCG oracle produced %zu case lines, expected %zu\n",
                     cases.size(), sizeof(kExpected) / sizeof(kExpected[0]));
    }
    const size_t count = sizeof(kExpected) / sizeof(kExpected[0]);
    for (size_t i = 0; i < count && i < cases.size(); i++) {
        if (cases[i].name != kExpected[i].name || cases[i].verdict != kExpected[i].verdict) {
            std::fprintf(stderr,
                         "mmio_guard_test: TCG oracle diverged at case %zu: got %s:%s, expected "
                         "%s:%s\n",
                         i, cases[i].name.c_str(), cases[i].verdict.c_str(), kExpected[i].name,
                         kExpected[i].verdict);
            ok = false;
        }
    }
    return ok;
}

/* 旧守护缺失（多半是 stale 构建）的特征：rc=70、stderr 是 guest MMIO ... failed、
 * stdout 是 oracle 的前缀。用来在失败时给出「重建二进制」的提示，不是登记开关。 */
bool looks_like_known_f1(const RunResult &xlt, const std::string &oracle_out)
{
    if (xlt.rc == 0) {
        return false;
    }
    if (xlt.err.find("guest MMIO read failed") == std::string::npos &&
        xlt.err.find("guest MMIO write failed") == std::string::npos) {
        return false;
    }
    const std::vector<std::string> want = split_lines(oracle_out);
    const std::vector<std::string> got = split_lines(xlt.out);
    if (got.size() >= want.size()) {
        return false;
    }
    for (size_t i = 0; i < got.size(); i++) {
        if (got[i] != want[i]) {
            return false;
        }
    }
    return true;
}

void print_first_diff(const std::string &oracle_out, const std::string &xlt_out)
{
    const std::vector<std::string> want = split_lines(oracle_out);
    const std::vector<std::string> got = split_lines(xlt_out);
    const size_t common = want.size() < got.size() ? want.size() : got.size();
    for (size_t i = 0; i < common; i++) {
        if (want[i] != got[i]) {
            std::fprintf(stderr, "mmio_guard_test: first diff at line %zu\n    tcg: %s\n    xlt: %s\n",
                         i + 1, want[i].c_str(), got[i].c_str());
            return;
        }
    }
    if (want.size() != got.size()) {
        std::fprintf(stderr, "mmio_guard_test: line count differs: tcg %zu, xlt %zu\n", want.size(),
                     got.size());
        if (got.size() > common) {
            std::fprintf(stderr, "    xlt extra: %s\n", got[common].c_str());
        } else {
            std::fprintf(stderr, "    xlt missing: %s\n", want[common].c_str());
        }
    }
}

const char *env_or(const char *name, const char *fallback)
{
    const char *value = std::getenv(name);
    return value != nullptr && value[0] != '\0' ? value : fallback;
}

/* Prefer a tree-local build of the accelerator, then the documented install path.
 *
 * The F1 symptom ("guest MMIO read failed", rc 70) is exactly what a stale
 * qemu-8.2.2-xlt-build from before the guard produces, so pointing this test at
 * an unrelated install silently "reproduces" a bug the tree no longer has.
 * Build with `QEMU_WORK_DIR=<repo>/build/qemu xlt/qemu/build-xlt.sh` and the
 * first candidate below picks it up; XLT_XLT_QEMU still overrides everything. */
std::string default_xlt_binary(const std::string &root)
{
    const std::string candidates[] = {
        root + "/build/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64",
        root + "/../build/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64",
        root + "/qemu/qemu-8.2.2-xlt-build/qemu-system-aarch64",
        kDefaultXlt,
    };
    for (const std::string &candidate : candidates) {
        if (is_executable(candidate)) {
            return candidate;
        }
    }
    return kDefaultXlt;
}

void print_stderr_tail(const std::string &err)
{
    const std::vector<std::string> lines = split_lines(err);
    size_t first = lines.size() > 5 ? lines.size() - 5 : 0;
    for (size_t i = first; i < lines.size(); i++) {
        std::fprintf(stderr, "    xlt stderr: %s\n", lines[i].c_str());
    }
}

} // namespace

int main()
{
    const std::string root = env_or("XLT_ROOT", ".");
    const std::string tcg = env_or("XLT_TCG_QEMU", kDefaultTcg);
    const std::string xlt = env_or("XLT_XLT_QEMU", default_xlt_binary(root).c_str());

    if (!is_executable(tcg) || !is_executable(xlt)) {
        std::fprintf(stderr,
                     "mmio_guard_test: SKIP — missing QEMU (tcg=%s, xlt=%s).\n"
                     "    Set XLT_TCG_QEMU / XLT_XLT_QEMU to the two qemu-system-aarch64 "
                     "builds.\n",
                     tcg.c_str(), xlt.c_str());
        return 0;
    }

    const std::string elf = root + "/build/fixtures/p2/mmio_guard.elf";
    if (!file_exists(elf)) {
        const std::string build = root + "/tests/fixtures/p2/mmio_guard/build.sh";
        if (!file_exists(build)) {
            std::fprintf(stderr, "mmio_guard_test: FAIL — missing fixture build script %s\n",
                         build.c_str());
            return 1;
        }
        const RunResult built = run(shell_quote(build) + " " + shell_quote(elf));
        if (built.rc != 0) {
            std::fprintf(stderr, "mmio_guard_test: FAIL — fixture build failed (rc=%d)\n%s",
                         built.rc, built.err.c_str());
            return 1;
        }
    }

    /* TCG 是 oracle。`-serial stdio` 在重定向下直接写 fd 1。 */
    const std::string common = " -cpu cortex-a76 -smp 1 -m 256M -kernel " + shell_quote(elf) +
                               " -display none -serial stdio -monitor none -no-reboot";
    const RunResult tcg_run =
        run("timeout 120 " + shell_quote(tcg) + " -M virt,gic-version=3 -accel tcg -net none" + common);
    if (tcg_run.rc != 0) {
        std::fprintf(stderr, "mmio_guard_test: FAIL — TCG oracle run failed (rc=%d)\n%s",
                     tcg_run.rc, tcg_run.err.c_str());
        return 1;
    }
    if (!check_oracle(tcg_run.out)) {
        std::fprintf(stderr, "mmio_guard_test: FAIL — fixture/oracle drift:\n");
        print_cases(parse_cases(tcg_run.out));
        return 1;
    }

    const RunResult xlt_run =
        run("timeout 120 env XLT_P2_FORCE=1 " + shell_quote(xlt) + " -M xlt -accel xlt" + common);
    const bool same = xlt_run.rc == 0 && xlt_run.out == tcg_run.out;

    if (same) {
        std::printf("mmio_guard_test: pass — xlt matches the TCG oracle (%zu cases)\n",
                    sizeof(kExpected) / sizeof(kExpected[0]) - 1);
        return 0;
    }

    const bool known_f1 = looks_like_known_f1(xlt_run, tcg_run.out);
    if (known_f1) {
        std::fprintf(stderr,
                     "mmio_guard_test: FAIL — known F1 gap reproduced (rc=%d, xlt: "
                     "'guest MMIO ... failed') against %s.\n"
                     "    The guard has been in the tree since 540570e; a binary without it is a "
                     "stale build. Rebuild with `QEMU_WORK_DIR=<repo>/build/qemu "
                     "xlt/qemu/build-xlt.sh` or point XLT_XLT_QEMU at the fresh binary.\n",
                     xlt_run.rc, xlt.c_str());
        print_stderr_tail(xlt_run.err);
        return 1;
    }

    std::fprintf(stderr, "mmio_guard_test: FAIL — xlt output differs from the TCG oracle (rc=%d)\n",
                 xlt_run.rc);
    print_first_diff(tcg_run.out, xlt_run.out);
    if (!xlt_run.err.empty()) {
        print_stderr_tail(xlt_run.err);
    }
    return 1;
}
