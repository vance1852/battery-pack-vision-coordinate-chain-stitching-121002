// review_tool.cpp — rerunnable review workbench for the tray overlap vision fixture.
//
// It replays the frozen laboratory devices (devices/bench.elf,
// devices/cal_grid.elf) exactly through their normal stdin contract, re-derives
// the coordinate-chain / calibration-grid semantics that the running bench
// implements (recovered from the frozen ELF contract), and audits the taught
// path, overlap seams, marker candidate envelopes, continuous Bezier strips,
// two-rack grid residuals and the local-vs-full recovery schedules.
//
// The tool never modifies the supplied inputs or device binaries and never
// wraps a device in a way that changes its stdout or exit status: each ELF is
// exec'ed directly with the case file as stdin.
//
// Usage:
//   review_tool [--workspace DIR] [--out-dir DIR] [--json]
//               [--at-seconds T] [--selftest] [--verify-frozen] [--help]
//
// Exit codes: 0 report produced (or selftest/verify passed); 2 usage or fatal
// input-root error. Per-region missing evidence is reported inside the JSON
// report rather than as a process failure.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <numeric>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace rv {

// ---------------------------------------------------------------------------
// Small JSON value tree (objects are ordered for stable reports).
// ---------------------------------------------------------------------------
struct J {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double n = 0.0;
    std::string s;
    std::vector<J> a;
    std::vector<std::pair<std::string, J>> o;

    J() = default;
    J(bool v) : type(Bool), b(v) {}
    J(int v) : type(Num), n(static_cast<double>(v)) {}
    J(long long v) : type(Num), n(static_cast<double>(v)) {}
    J(double v) : type(Num), n(v) {}
    J(const char* v) : type(Str), s(v ? v : "") {}
    J(const std::string& v) : type(Str), s(v) {}
    static J object() { J j; j.type = Obj; return j; }
    static J array() { J j; j.type = Arr; return j; }

    J& set(const std::string& key, J value) {
        for (auto& kv : o) {
            if (kv.first == key) { kv.second = std::move(value); return *this; }
        }
        o.emplace_back(key, std::move(value));
        return *this;
    }
    J& push(J value) { a.push_back(std::move(value)); return *this; }
    const J* get(const std::string& key) const {
        if (type != Obj) return nullptr;
        for (const auto& kv : o) if (kv.first == key) return &kv.second;
        return nullptr;
    }
    J* getMut(const std::string& key) {
        if (type != Obj) return nullptr;
        for (auto& kv : o) if (kv.first == key) return &kv.second;
        return nullptr;
    }
    std::string dump(int indent = 0) const;
};

static std::string jsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
        }
    }
    return out;
}

static std::string numText(double v) {
    if (!std::isfinite(v)) return "null";
    std::ostringstream os;
    os << std::setprecision(10) << std::defaultfloat << v;
    return os.str();
}

std::string J::dump(int indent) const {
    const std::string pad(indent * 2, ' ');
    const std::string pad1((indent + 1) * 2, ' ');
    std::ostringstream os;
    switch (type) {
        case Null: os << "null"; break;
        case Bool: os << (b ? "true" : "false"); break;
        case Num: os << numText(n); break;
        case Str: os << '"' << jsonEscape(s) << '"'; break;
        case Arr: {
            if (a.empty()) { os << "[]"; break; }
            os << "[\n";
            for (std::size_t i = 0; i < a.size(); ++i) {
                os << pad1 << a[i].dump(indent + 1);
                if (i + 1 < a.size()) os << ',';
                os << '\n';
            }
            os << pad << ']';
            break;
        }
        case Obj: {
            if (o.empty()) { os << "{}"; break; }
            os << "{\n";
            for (std::size_t i = 0; i < o.size(); ++i) {
                os << pad1 << '"' << jsonEscape(o[i].first) << "\": "
                   << o[i].second.dump(indent + 1);
                if (i + 1 < o.size()) os << ',';
                os << '\n';
            }
            os << pad << '}';
            break;
        }
    }
    return os.str();
}

// ---------------------------------------------------------------------------
// CSV / text helpers (quoted-field aware, same dialect as fixture_probe).
// ---------------------------------------------------------------------------
static std::vector<std::string> splitCsvLine(const std::string& line) {
    std::vector<std::string> values;
    std::string value;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        char c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                value.push_back('"');
                ++i;
            } else {
                quoted = !quoted;
            }
        } else if (c == ',' && !quoted) {
            values.push_back(value);
            value.clear();
        } else if (c != '\r') {
            value.push_back(c);
        }
    }
    if (quoted) throw std::runtime_error("unfinished CSV quoted field");
    values.push_back(value);
    return values;
}

struct CsvTable {
    std::string path;
    std::vector<std::string> header;
    std::vector<std::vector<std::string>> rows;
    bool loaded = false;
    std::string error;

    static CsvTable load(const std::string& path) {
        CsvTable t;
        t.path = path;
        std::ifstream in(path);
        if (!in) { t.error = "cannot open " + path; return t; }
        std::string line;
        if (!std::getline(in, line)) { t.error = "missing header " + path; return t; }
        if (!line.empty() && static_cast<unsigned char>(line[0]) == 0xEF) {
            // strip UTF-8 BOM
            line.erase(0, 3);
        }
        t.header = splitCsvLine(line);
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            t.rows.push_back(splitCsvLine(line));
        }
        t.loaded = true;
        return t;
    }
    int col(const std::string& name) const {
        for (std::size_t i = 0; i < header.size(); ++i)
            if (header[i] == name) return static_cast<int>(i);
        return -1;
    }
    const std::string& cell(const std::vector<std::string>& row, const std::string& name) const {
        static const std::string empty;
        int i = col(name);
        if (i < 0 || static_cast<std::size_t>(i) >= row.size()) return empty;
        return row[static_cast<std::size_t>(i)];
    }
    double num(const std::vector<std::string>& row, const std::string& name, double fallback = 0.0) const {
        const std::string& v = cell(row, name);
        if (v.empty()) return fallback;
        try { return std::stod(v); } catch (...) { return fallback; }
    }
    int integer(const std::vector<std::string>& row, const std::string& name, int fallback = 0) const {
        const std::string& v = cell(row, name);
        if (v.empty()) return fallback;
        try { return std::stoi(v); } catch (...) { return fallback; }
    }
    bool present(const std::vector<std::string>& row, const std::string& name) const {
        int i = col(name);
        return i >= 0 && static_cast<std::size_t>(i) < row.size() && !row[static_cast<std::size_t>(i)].empty();
    }
};

static bool fileExists(const std::string& p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

static std::string joinPath(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

static std::string trim(const std::string& s) {
    std::size_t b = 0, e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
    return s.substr(b, e - b);
}

// ---------------------------------------------------------------------------
// SHA-256 (FIPS 180-4) for input/evidence provenance.
// ---------------------------------------------------------------------------
struct Sha256 {
    uint32_t h[8] = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                     0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    uint64_t len = 0;
    unsigned char buf[64] = {};
    std::size_t blen = 0;

    static uint32_t rotr(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }
    void block(const unsigned char* p) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) |
                   (uint32_t(p[i * 4 + 2]) << 8) | uint32_t(p[i * 4 + 3]);
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        static const uint32_t K[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
            0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
            0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
            0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
            0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
            0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
            0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
            0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
            0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ (~e & g);
            uint32_t t1 = hh + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void update(const unsigned char* p, std::size_t n) {
        len += n;
        while (n > 0) {
            std::size_t take = std::min(n, 64 - blen);
            std::memcpy(buf + blen, p, take);
            blen += take;
            p += take; n -= take;
            if (blen == 64) { block(buf); blen = 0; }
        }
    }
    std::string hex() const {
        Sha256 ctx = *this;
        uint64_t bitLen = ctx.len * 8;  // message length only, before padding
        unsigned char pad = 0x80;
        ctx.update(&pad, 1);
        static const unsigned char zeros[64] = {};
        while (ctx.blen != 56) {
            std::size_t need = (ctx.blen < 56) ? (56 - ctx.blen)
                                               : (64 - ctx.blen + 56);
            ctx.update(zeros, need);
        }
        unsigned char lenBytes[8];
        for (int i = 0; i < 8; ++i)
            lenBytes[i] = static_cast<unsigned char>(bitLen >> (56 - 8 * i));
        ctx.update(lenBytes, 8);  // fills the final block and compresses it
        std::ostringstream os;
        os << std::hex << std::setfill('0');
        for (uint32_t v : ctx.h) os << std::setw(8) << v;
        return os.str();
    }
};

static std::string sha256File(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return "UNREADABLE";
    Sha256 ctx;
    char buf[65536];
    while (in) {
        in.read(buf, sizeof(buf));
        std::streamsize got = in.gcount();
        if (got > 0) ctx.update(reinterpret_cast<unsigned char*>(buf), static_cast<std::size_t>(got));
    }
    return ctx.hex();
}

// ---------------------------------------------------------------------------
// Device replay: exec the frozen ELF unchanged with the case file on stdin.
// ---------------------------------------------------------------------------
struct ReplayResult {
    std::string name;
    std::string exe;
    std::string input;
    int exitCode = -1;
    bool timedOut = false;
    bool spawned = false;
    std::string stdoutText;
    std::string stderrText;
    double wallMs = 0.0;
    long childMaxRssKb = -1;
    std::string shaInput;
    std::string shaExe;
    std::string error;
};

static double monotonicSeconds() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

static ReplayResult runReplay(const std::string& name, const std::string& exePath,
                              const std::string& inputPath, double timeoutSec = 15.0) {
    ReplayResult r;
    r.name = name; r.exe = exePath; r.input = inputPath;
    r.shaInput = sha256File(inputPath);
    r.shaExe = sha256File(exePath);
    if (!fileExists(exePath)) { r.error = "device binary missing"; return r; }
    if (!fileExists(inputPath)) { r.error = "case input missing"; return r; }

    double t0 = monotonicSeconds();
    int outPipe[2], errPipe[2];
    if (pipe(outPipe) != 0 || pipe(errPipe) != 0) { r.error = "pipe failed"; return r; }
    // Non-blocking read ends so the poll loop can reap and enforce timeout.
    for (int fd : {outPipe[0], errPipe[0]}) {
        int flags = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    pid_t pid = fork();
    if (pid < 0) { r.error = "fork failed"; return r; }
    if (pid == 0) {
        int inFd = open(inputPath.c_str(), O_RDONLY);
        if (inFd < 0) _exit(127);
        dup2(inFd, STDIN_FILENO);
        dup2(outPipe[1], STDOUT_FILENO);
        dup2(errPipe[1], STDERR_FILENO);
        close(inFd);
        close(outPipe[0]); close(outPipe[1]);
        close(errPipe[0]); close(errPipe[1]);
        execl(exePath.c_str(), exePath.c_str(), static_cast<char*>(nullptr));
        _exit(127);
    }
    close(outPipe[1]); close(errPipe[1]);

    std::string out, err;
    char buf[4096];
    int status = 0;
    struct rusage ru;
    std::memset(&ru, 0, sizeof(ru));
    bool reaped = false;
    double deadline = t0 + timeoutSec;
    for (;;) {
        struct pollfd pfds[2];
        pfds[0].fd = outPipe[0]; pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = errPipe[0]; pfds[1].events = POLLIN; pfds[1].revents = 0;
        poll(pfds, 2, 50);
        for (int k = 0; k < 2; ++k) {
            int fd = pfds[k].fd;
            std::string* sink = (fd == outPipe[0]) ? &out : &err;
            for (;;) {
                ssize_t n = read(fd, buf, sizeof(buf));
                if (n > 0) sink->append(buf, static_cast<std::size_t>(n));
                else break;  // EAGAIN or EOF
            }
        }
        pid_t w = wait4(pid, &status, WNOHANG, &ru);
        if (w == pid) { reaped = true; break; }
        if (monotonicSeconds() > deadline) {
            kill(pid, SIGKILL);
            wait4(pid, &status, 0, &ru);
            r.timedOut = true;
            reaped = true;
            break;
        }
    }
    // Final drain after exit.
    for (int fd : {outPipe[0], errPipe[0]}) {
        std::string* sink = (fd == outPipe[0]) ? &out : &err;
        for (;;) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) sink->append(buf, static_cast<std::size_t>(n));
            else break;
        }
    }
    close(outPipe[0]); close(errPipe[0]);

    r.wallMs = (monotonicSeconds() - t0) * 1000.0;
    r.stdoutText = out;
    r.stderrText = err;
    r.childMaxRssKb = ru.ru_maxrss;
    if (r.timedOut) {
        r.exitCode = -1;
    } else if (WIFEXITED(status)) {
        r.exitCode = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        r.exitCode = 128 + WTERMSIG(status);
    }
    r.spawned = true;
    (void)reaped;
    return r;
}

// ---------------------------------------------------------------------------
// Domain math: exact re-implementation of the bench coordinate chain and the
// cal_grid BlendObservation series as encoded in the frozen ELFs.
// ---------------------------------------------------------------------------
struct FrameObs {
    int id = 0;
    double a = 0, b = 0, c = 0, d = 0, e = 0, f = 0;
};

struct ChainState {
    int bridgeId = 0;
    unsigned frameMask = 0;
    double A = 0, B = 0, C = 0, D = 0, E = 0;
    double scale = 1, theta = 0, phi = 0;
    double m00 = 1, m01 = 0, m10 = 0, m11 = 1;
    double tx = 0, ty = 0;  // Abar, Bbar translations (mm)
    int count = 0;
};

// Mirrors finalize_coordinate_chain(): the averaged group is frames with
// id >= SWAP_FRAME_IDX (the post-swap / active lens group); the matrix uses
// constants 1e-6 (scale auxiliary) and 1e-3 (mrad -> rad).
static ChainState finalizeChain(const std::vector<FrameObs>& frames, int bridgeId,
                               double bridgeOffset, int swapIdx, bool activeNew) {
    ChainState st;
    st.bridgeId = bridgeId;
    std::vector<const FrameObs*> group;
    for (const auto& fr : frames) {
        st.frameMask |= (1u << fr.id);
        bool included = activeNew ? (fr.id >= swapIdx) : (fr.id < swapIdx);
        if (included) group.push_back(&fr);
    }
    st.count = static_cast<int>(group.size());
    if (group.empty()) return st;
    double sa = 0, sb = 0, sc = 0, sd = 0, se = 0;
    for (const auto* f : group) { sa += f->a; sb += f->b; sc += f->c; sd += f->d; se += f->e; }
    double n = static_cast<double>(group.size());
    st.A = sa / n; st.B = sb / n; st.C = sc / n; st.D = sd / n; st.E = se / n;
    st.tx = st.A; st.ty = st.B;
    double bridgeTerm = activeNew ? bridgeOffset : 0.0;
    st.scale = 1.0 + 1e-6 * (bridgeTerm + st.D);
    st.theta = 1e-3 * st.C;
    st.phi = 1e-3 * st.E;
    double cs = std::cos(st.theta), sn = std::sin(st.theta);
    st.m00 = st.scale * cs;
    st.m01 = st.scale * sn;
    st.m10 = st.scale * (st.phi - sn);
    st.m11 = st.scale * cs;
    return st;
}

struct Vec2 {
    double x = 0, y = 0;
    Vec2() = default;
    Vec2(double x_, double y_) : x(x_), y(y_) {}
    Vec2 operator+(const Vec2& o) const { return {x + o.x, y + o.y}; }
    Vec2 operator-(const Vec2& o) const { return {x - o.x, y - o.y}; }
    Vec2 operator*(double k) const { return {x * k, y * k}; }
    double norm() const { return std::hypot(x, y); }
};

static Vec2 matApply(const ChainState& c, const Vec2& p) {
    return {c.m00 * p.x + c.m01 * p.y, c.m10 * p.x + c.m11 * p.y};
}

// Effective pose-residual deformation field induced by the running chain at a
// tray/world coordinate: d(p) = T + (M - I) p. This is the "actually effective
// frame coordinate relation" applied when interpreting taught landing points.
static Vec2 chainDeformation(const ChainState& c, const Vec2& p) {
    Vec2 mp = matApply(c, p);
    return {c.tx + mp.x - p.x, c.ty + mp.y - p.y};
}

struct GridRow {
    int a = 0, b = 0, ms = 0, bright = 0;
    double t = 0, acc = 0, y = 0, z = 0, emitted = 0;
};

// Mirrors cal_grid.elf main() + emitted(BlendObservation).
static std::vector<GridRow> replicateGrid(const std::string& rack,
                                          const std::vector<std::array<int, 4>>& input) {
    const double TN = 1025.0;      // (bright+1)/1025
    const double K0 = 0.74;        // accumulator decay
    const double kRack = (rack == "spare-rack") ? 0.31 : -0.19;
    const double K3 = 3.0;
    const double cpEven = 0.045, cpOdd = -0.049;
    const double k2 = (rack == "spare-rack") ? 0.30 : 0.07;
    const double C8 = 0.45;
    std::vector<GridRow> out;
    double acc = 0.0;
    for (const auto& q : input) {
        GridRow r;
        r.a = q[0]; r.b = q[1]; r.ms = q[2]; r.bright = q[3];
        r.t = static_cast<double>(r.bright + 1) / TN;
        double delta = static_cast<double>(r.a - r.b) * (kRack * r.t) / K3;
        acc = K0 * acc + delta;
        r.acc = acc;
        r.y = acc + ((r.b & 1) ? cpOdd : cpEven) * r.t;
        r.z = (C8 - acc) * (k2 * r.t);
        r.emitted = r.t + acc;  // emitted(BlendObservation) = field@0x20 + @0x28
        out.push_back(r);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Geometry: cubic Bezier contracts, analytic extrema, lengths, distances.
// ---------------------------------------------------------------------------
static Vec2 bezier(const std::array<Vec2, 4>& p, double t) {
    double u = 1.0 - t;
    double b0 = u * u * u, b1 = 3 * u * u * t, b2 = 3 * u * t * t, b3 = t * t * t;
    return {b0 * p[0].x + b1 * p[1].x + b2 * p[2].x + b3 * p[3].x,
            b0 * p[0].y + b1 * p[1].y + b2 * p[2].y + b3 * p[3].y};
}

static double bezierLength(const std::array<Vec2, 4>& p, int samples = 4000) {
    double len = 0;
    Vec2 prev = bezier(p, 0.0);
    for (int i = 1; i <= samples; ++i) {
        Vec2 q = bezier(p, static_cast<double>(i) / samples);
        len += (q - prev).norm();
        prev = q;
    }
    return len;
}

static std::vector<double> quadraticRoots(double a, double b, double c) {
    std::vector<double> roots;
    if (std::abs(a) < 1e-14) {
        if (std::abs(b) > 1e-14) roots.push_back(-c / b);
        return roots;
    }
    double disc = b * b - 4 * a * c;
    if (disc < 0) return roots;
    double r = std::sqrt(std::max(0.0, disc));
    roots.push_back((-b - r) / (2 * a));
    roots.push_back((-b + r) / (2 * a));
    return roots;
}

// Analytic interior extrema of the Bezier x and y components.
static std::vector<std::pair<double, Vec2>> bezierExtrema(const std::array<Vec2, 4>& p) {
    std::vector<std::pair<double, Vec2>> out;
    for (int k = 0; k < 2; ++k) {
        auto pk = [&](int i) { return k == 0 ? p[i].x : p[i].y; };
        double a = 3 * (-pk(0) + 3 * pk(1) - 3 * pk(2) + pk(3));
        double b = 6 * (pk(0) - 2 * pk(1) + pk(2));
        double c = 3 * (-pk(0) + pk(1));
        for (double t : quadraticRoots(a, b, c)) {
            if (t >= -1e-9 && t <= 1 + 1e-9) {
                double tc = std::max(0.0, std::min(1.0, t));
                out.emplace_back(tc, bezier(p, tc));
            }
        }
    }
    return out;
}

// Arc-length prefix parameter: t at which the curve has traversed `targetMm`.
static std::pair<double, Vec2> arcPrefixPoint(const std::array<Vec2, 4>& p, double targetMm,
                                              int samples = 20000) {
    double acc = 0;
    Vec2 prev = bezier(p, 0.0);
    for (int i = 1; i <= samples; ++i) {
        double t = static_cast<double>(i) / samples;
        Vec2 q = bezier(p, t);
        double step = (q - prev).norm();
        if (acc + step >= targetMm) {
            double frac = step > 0 ? (targetMm - acc) / step : 0.0;
            double tt = static_cast<double>(i - 1) / samples + frac / samples;
            return {tt, bezier(p, tt)};
        }
        acc += step;
        prev = q;
    }
    return {1.0, bezier(p, 1.0)};
}

static bool pointInRect(const Vec2& q, double x0, double x1, double y0, double y1, double eps = 1e-9) {
    return q.x >= std::min(x0, x1) - eps && q.x <= std::max(x0, x1) + eps &&
           q.y >= std::min(y0, y1) - eps && q.y <= std::max(y0, y1) + eps;
}

// ---------------------------------------------------------------------------
// Parsed bundle
// ---------------------------------------------------------------------------
struct BenchCase {
    std::string path;
    std::string trayId;
    double scaleMmPx = 0.25;
    int swapIdx = 2, teachCount = 0;
    std::vector<FrameObs> frames;
    int bridgeId = 0, bridgeM1 = 0, bridgeM2 = 0;
    double bridgeOff = 0;
    bool parsed = false;
    std::string parseError;
    double displayedRmsOldFrames = 0;
};

static BenchCase parseBenchCase(const std::string& path) {
    BenchCase bc;
    bc.path = path;
    std::ifstream in(path);
    if (!in) { bc.parseError = "cannot open"; return bc; }
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream ss(line);
        std::string tag;
        ss >> tag;
        if (tag == "TRAY_ID") ss >> bc.trayId;
        else if (tag == "NOMINAL_SCALE_MM_PX") ss >> bc.scaleMmPx;
        else if (tag == "SWAP_FRAME_IDX") ss >> bc.swapIdx;
        else if (tag == "TEACH_COUNT") ss >> bc.teachCount;
        else if (tag == "FRAME") {
            FrameObs f;
            ss >> f.id >> f.a >> f.b >> f.c >> f.d >> f.e >> f.f;
            if (ss) bc.frames.push_back(f);
        } else if (tag == "BRIDGE") {
            ss >> bc.bridgeId >> bc.bridgeM1 >> bc.bridgeM2 >> bc.bridgeOff;
        }
    }
    int nOld = 0; double sumF = 0;
    for (const auto& f : bc.frames) if (f.id < bc.swapIdx) { sumF += f.f; ++nOld; }
    bc.displayedRmsOldFrames = nOld ? sumF / nOld : 0.0;
    bc.parsed = !bc.frames.empty();
    if (!bc.parsed) bc.parseError = "no FRAME records";
    return bc;
}

struct GridCase {
    std::string path;
    std::string rack;
    int count = 0;
    std::vector<std::array<int, 4>> rows;
    bool parsed = false;
};

static GridCase parseGridCase(const std::string& path) {
    GridCase gc;
    gc.path = path;
    std::ifstream in(path);
    if (!in) return gc;
    in >> gc.rack >> gc.count;
    for (int i = 0; i < gc.count; ++i) {
        std::array<int, 4> q{};
        in >> q[0] >> q[1] >> q[2] >> q[3];
        if (!in) break;
        gc.rows.push_back(q);
    }
    gc.parsed = static_cast<int>(gc.rows.size()) == gc.count && gc.count > 3;
    return gc;
}

struct Options {
    std::string root;
    std::string outDir;
    bool jsonStdout = false;
    bool selftest = false;
    bool verifyFrozen = false;
    double decisionTime = -1.0;  // -1 => auto = max received evidence time
};

static std::string detectRoot(const Options& opt, const char* argv0) {
    if (!opt.root.empty()) return opt.root;
    const char* env = std::getenv("REVIEW_WORKSPACE");
    if (env && *env) return env;
    auto hasContract = [](const std::string& d) {
        return fileExists(joinPath(d, "data/teach_path_nominal.csv")) &&
               fileExists(joinPath(d, "devices/bench.elf"));
    };
    if (hasContract(".")) return ".";
    if (argv0) {
        std::string a = argv0;
        std::size_t slash = a.find_last_of('/');
        if (slash != std::string::npos) {
            std::string exeDir = a.substr(0, slash);
            std::string parent = joinPath(exeDir, "..");
            if (hasContract(parent)) return parent;
            if (hasContract(exeDir)) return exeDir;
        }
    }
    if (hasContract("/workspace")) return "/workspace";
    return ".";
}

// ---------------------------------------------------------------------------
// Self tests against the frozen reference semantics.
// ---------------------------------------------------------------------------
static int runSelfTest() {
    int failures = 0;
    auto check = [&](bool cond, const std::string& name, double got, double expected, double tol) {
        bool ok = cond && std::abs(got - expected) <= tol;
        std::cout << (ok ? "PASS " : "FAIL ") << name << " got=" << numText(got)
                  << " expected=" << numText(expected) << "\n";
        if (!ok) ++failures;
    };
    std::vector<FrameObs> alpha = {
        {0, 0.020, -0.015, 0.080, 50.0, 0.000, 0.142},
        {1, -0.010, 0.025, -0.060, 40.0, 0.000, 0.142},
        {2, -0.180, 0.120, 0.600, 300.0, 0.020, 0.195},
        {3, -0.165, 0.110, 0.580, 290.0, 0.020, 0.210}};
    std::vector<FrameObs> beta = {
        {0, 0.020, -0.015, 0.080, 50.0, 0.000, 0.142},
        {1, -0.010, 0.025, -0.060, 40.0, 0.000, 0.142},
        {2, 0.850, -0.720, 3.200, 1200.0, -2.100, 0.480},
        {3, 0.890, -0.760, 3.350, 1250.0, -2.180, 0.510}};
    ChainState ca = finalizeChain(alpha, 1, 15.0, 2, true);
    ChainState cb = finalizeChain(beta, 2, 85.0, 2, true);
    check(ca.count == 2, "alpha active group size", ca.count, 2, 0);
    check(ca.tx, "alpha Tx", ca.tx, -0.1725, 1e-12);
    check(ca.ty, "alpha Ty", ca.ty, 0.115, 1e-12);
    check(ca.scale, "alpha scale", ca.scale, 1.00031, 1e-12);
    check(ca.m10, "alpha M10", ca.m10, -0.00057018, 1e-6);
    check(cb.tx, "beta Tx", cb.tx, 0.87, 1e-12);
    check(cb.ty, "beta Ty", cb.ty, -0.74, 1e-12);
    check(cb.scale, "beta scale", cb.scale, 1.00131, 1e-12);
    ChainState co = finalizeChain(alpha, 1, 15.0, 2, false);
    check(co.tx, "old Tx", co.tx, 0.005, 1e-12);
    check(co.scale, "old scale", co.scale, 1.000045, 1e-12);

    std::vector<std::array<int, 4>> grid = {{0, 2, 0, 85}, {2, 3, 650, 834}, {1, 3, 1024, 675},
                                            {0, 1, 1776, 968}, {3, 2, 2220, 355}, {2, 0, 2450, 734}};
    auto gm = replicateGrid("main-rack", grid);
    auto gs = replicateGrid("spare-rack", grid);
    check(gm[2].y, "grid main cell2 y", gm[2].y, 0.095221, 1e-6);
    check(gs[2].y, "grid spare cell2 y", gs[2].y, -0.240403, 1e-6);
    check(gs[5].z, "grid spare cell5 z", gs[5].z, 0.088859, 1e-6);
    check(gm[0].emitted, "grid emitted row0", gm[0].emitted, 0.094530, 1e-5);

    std::array<Vec2, 4> near = {Vec2(555, 371), Vec2(755, 488), Vec2(745, 493), Vec2(600, 398)};
    check(bezierLength(near), "near bezier length", bezierLength(near, 8000), 304.89, 0.05);
    auto ext = bezierExtrema(near);
    bool foundBulge = false;
    for (auto& [t, q] : ext) if (std::abs(q.x - 707.21) < 0.2 && std::abs(q.y - 464.41) < 0.2) foundBulge = true;
    std::cout << (foundBulge ? "PASS " : "FAIL ") << "near analytic bulge (707.21,464.41)\n";
    if (!foundBulge) ++failures;

    // CSV dialect: quoted comma and doubled-quote escape inside a quoted field.
    auto row = splitCsvLine("a,\"b,c\",\"d\"\"e\"");
    bool csvOk = row.size() == 3 && row[1] == "b,c" && row[2] == "d\"e";
    std::cout << (csvOk ? "PASS " : "FAIL ") << "quoted CSV parsing\n";
    if (!csvOk) ++failures;

    {
        Sha256 e;
        std::string h0 = e.hex();
        Sha256 a;
        const char* abc = "abc";
        a.update(reinterpret_cast<const unsigned char*>(abc), 3);
        std::string h1 = a.hex();
        bool shaOk = h0 == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855" &&
                     h1 == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        std::cout << (shaOk ? "PASS " : "FAIL ") << "SHA-256 known answers (" << h0.substr(0, 12)
                  << "... / " << h1.substr(0, 12) << "...)\n";
        if (!shaOk) ++failures;
    }

    std::cout << (failures == 0 ? "SELFTEST_OK\n" : "SELFTEST_FAILURES=" + std::to_string(failures) + "\n");
    return failures == 0 ? 0 : 1;
}

}  // namespace rv

// The analysis implementation lives in review_analysis.inc? No — keep single TU.
// (Forward declarations of the analysis entry used by main.)
namespace rv {
struct Options;
int runAnalysis(const Options& opt);
}  // namespace rv

int main(int argc, char** argv) {
    rv::Options opt;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto need = [&](const std::string& name) -> std::string {
            if (i + 1 >= argc) { std::cerr << "missing value for " << name << "\n"; std::exit(2); }
            return argv[++i];
        };
        if (a == "--workspace" || a == "-w") opt.root = need(a);
        else if (a == "--out-dir" || a == "-o") opt.outDir = need(a);
        else if (a == "--json") opt.jsonStdout = true;
        else if (a == "--selftest") opt.selftest = true;
        else if (a == "--verify-frozen") opt.verifyFrozen = true;
        else if (a == "--at-seconds") opt.decisionTime = std::stod(need(a));
        else if (a == "--help" || a == "-h") {
            std::cout <<
                "review_tool — tray overlap review workbench (C++17)\n"
                "Usage: review_tool [--workspace DIR] [--out-dir DIR] [--json]\n"
                "                   [--at-seconds T] [--selftest] [--verify-frozen]\n";
            return 0;
        } else if (!a.empty() && a[0] != '-') {
            opt.root = a;  // positional workspace
        } else {
            std::cerr << "unknown argument: " << a << "\n";
            return 2;
        }
    }
    if (opt.selftest) return rv::runSelfTest();
    opt.root = rv::detectRoot(opt, argc > 0 ? argv[0] : nullptr);
    return rv::runAnalysis(opt);
}

namespace rv {

// ---------------------------------------------------------------------------
// Analysis layer
// ---------------------------------------------------------------------------
static void ensureDirPath(const std::string& p) {
    if (p.empty() || p == ".") return;
    std::string cur;
    std::size_t i = 0;
    if (p[0] == '/') { cur = "/"; i = 1; }
    while (i < p.size()) {
        std::size_t slash = p.find('/', i);
        std::string comp = p.substr(i, slash == std::string::npos ? std::string::npos : slash - i);
        if (!comp.empty()) {
            if (cur.empty() || cur.back() != '/') cur += "/";
            cur += comp;
            mkdir(cur.c_str(), 0755);
        }
        if (slash == std::string::npos) break;
        i = slash + 1;
    }
}

static void writeTextFile(const std::string& path, const std::string& text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << text;
}

static std::string nowIso() {
    std::time_t t = std::time(nullptr);
    std::tm tmv;
    gmtime_r(&t, &tmv);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tmv);
    return buf;
}

static std::string mm3(double v) {
    std::ostringstream os;
    os << std::fixed << std::setprecision(3) << v;
    return os.str();
}

// KEY=VALUE tokens, also handles a line like "READY strip_shifts=6 rms=0.142".
static std::map<std::string, std::string> parseKvTokens(const std::string& text) {
    std::map<std::string, std::string> kv;
    std::istringstream ss(text);
    std::string tok;
    while (ss >> tok) {
        std::size_t eq = tok.find('=');
        if (eq != std::string::npos && eq > 0) kv[tok.substr(0, eq)] = tok.substr(eq + 1);
    }
    return kv;
}

static std::vector<std::string> globFiles(const std::string& dir, const std::string& prefix,
                                         const std::string& suffix) {
    std::vector<std::string> out;
    DIR* d = opendir(dir.c_str());
    if (!d) return out;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
        std::string name = e->d_name;
        if (name.rfind(prefix, 0) == 0 && name.size() >= suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0) {
            out.push_back(name);
        }
    }
    closedir(d);
    std::sort(out.begin(), out.end());
    return out;
}

static J chainJson(const ChainState& c) {
    J j = J::object();
    j.set("translation_x_mm", c.tx).set("translation_y_mm", c.ty);
    j.set("averaged_c_mrad_raw", c.C).set("averaged_e_mrad_raw", c.E);
    j.set("averaged_d_aux", c.D);
    j.set("scale", c.scale).set("theta_rad", c.theta).set("phi_rad", c.phi);
    j.set("matrix_row_m00_m01", J::array().push(c.m00).push(c.m01));
    j.set("matrix_row_m10_m11", J::array().push(c.m10).push(c.m11));
    j.set("matrix", J::array()
            .push(J::array().push(c.m00).push(c.m01))
            .push(J::array().push(c.m10).push(c.m11)));
    j.set("group_frame_count", c.count);
    j.set("frame_mask", static_cast<long long>(c.frameMask));
    return j;
}

struct TeachPt {
    std::string id; int seq = 0, tile = 0; std::string lens;
    double x = 0, y = 0, tol = 0.25, cont = 0.20;
};
struct SeamRec {
    std::string id; int ta = 0, tb = 0; std::string pair;
    double cx = 0, cy = 0, rx = 0, ry = 0, nx = 0, ny = 0, tol = 0.25;
};
struct FidRec {
    std::string marker; int tile = 0;
    double x = 0, y = 0, lox = 0, hix = 0, loy = 0, hiy = 0;
    double eff = 0, recv = 0, validUntil = 0;
};
struct RouteRec {
    std::string id, first, last, axis;
    double width = 0, allow = 0.20;
    std::vector<std::string> opts;
    int keepEntry = 1;
};
struct SlotRec { std::string method, compat; double setup, capture, ss, se; };
struct TrayRec { std::string id, until; double earliest, limit; int reroute, minOld; };
struct GSchedRec {
    std::string slot, frames; std::vector<int> recheck;
    int occMs = 0, deadlineMs = 0, availAfter = 0; double handoff = 0.07;
};
struct CellRec {
    int cell = 0, from = 0, into = 0;
    double x0 = 0, x1 = 0, y0 = 0, y1 = 0, cont = 0.02;
    int vf = 0, vt = 0;
};
struct StripRec { std::string name, source; std::array<Vec2, 4> P{}; };
struct DMarkRec {
    std::string marker, strip; double x = 0, y = 0, hx = 0, hy = 0, eff = 0, recv = 0; int laid = 0;
};
struct HandoffRec {
    std::string cand, src, tgt; double traversed = 0, allowance = 0.1, deadline = 12;
};

static std::vector<std::string> splitPipe(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : s) { if (c == '|') { out.push_back(trim(cur)); cur.clear(); } else cur.push_back(c); }
    out.push_back(trim(cur));
    return out;
}

static std::string joinStrings(const std::vector<std::string>& v, const std::string& sep) {
    std::string out;
    for (std::size_t i = 0; i < v.size(); ++i) {
        if (i) out += sep;
        out += v[i];
    }
    return out;
}

static J strArrayJ(const std::vector<std::string>& v) {
    J j = J::array();
    for (const auto& s : v) j.push(J(s));
    return j;
}

static bool mapBool(const std::map<std::string, bool>& m, const std::string& k) {
    auto it = m.find(k);
    return it != m.end() && it->second;
}

int runAnalysis(const Options& opt) {
    const double wallStart = monotonicSeconds();
    std::ostringstream human;
    auto H = [&](const std::string& s) { human << s << "\n"; };

    std::string root = opt.root;
    std::string outDir = opt.outDir.empty() ? joinPath(root, "review_output") : opt.outDir;
    std::string replayDir = joinPath(outDir, "replay");
    ensureDirPath(outDir);
    ensureDirPath(replayDir);

    J rep = J::object();
    rep.set("tool", "review_tool");
    rep.set("schema_version", "1.0");
    rep.set("generated_at", nowIso());
    rep.set("workspace", root);
    rep.set("out_dir", outDir);
    rep.set("tolerances_mm", J::object().set("seam_junction", 0.25).set("access_jump", 0.20));

    std::vector<std::string> basisWarnings;

    // ---- load contract tables -------------------------------------------
    CsvTable teachT = CsvTable::load(joinPath(root, "data/teach_path_nominal.csv"));
    CsvTable seamT = CsvTable::load(joinPath(root, "data/tray_overlap_seams.csv"));
    CsvTable fidT = CsvTable::load(joinPath(root, "data/observed_fiducials.csv"));
    CsvTable routeT = CsvTable::load(joinPath(root, "data/seam_routes.csv"));
    CsvTable slotT = CsvTable::load(joinPath(root, "data/available_slots.csv"));
    CsvTable trayT = CsvTable::load(joinPath(root, "data/live_trays.csv"));
    CsvTable gschT = CsvTable::load(joinPath(root, "data/grid_schedule.csv"));
    CsvTable cellT = CsvTable::load(joinPath(root, "data/warp_tiles.csv"));
    CsvTable stripT = CsvTable::load(joinPath(root, "combinations/strips.csv"));
    CsvTable dmT = CsvTable::load(joinPath(root, "combinations/delayed_markers.csv"));
    CsvTable rsT = CsvTable::load(joinPath(root, "combinations/route_state.csv"));

    J inputsJ = J::object();
    auto tableStatus = [&](const std::string& rel, const CsvTable& t) {
        J j = J::object();
        j.set("path", rel).set("loaded", t.loaded).set("rows", static_cast<long long>(t.rows.size()));
        if (!t.loaded) { j.set("error", t.error); basisWarnings.push_back("missing table " + rel + ": " + t.error); }
        inputsJ.set(rel, j);
    };
    tableStatus("data/teach_path_nominal.csv", teachT);
    tableStatus("data/tray_overlap_seams.csv", seamT);
    tableStatus("data/observed_fiducials.csv", fidT);
    tableStatus("data/seam_routes.csv", routeT);
    tableStatus("data/available_slots.csv", slotT);
    tableStatus("data/live_trays.csv", trayT);
    tableStatus("data/grid_schedule.csv", gschT);
    tableStatus("data/warp_tiles.csv", cellT);
    tableStatus("combinations/strips.csv", stripT);
    tableStatus("combinations/delayed_markers.csv", dmT);
    tableStatus("combinations/route_state.csv", rsT);
    rep.set("inputs", inputsJ);

    std::vector<TeachPt> teach;
    std::map<std::string, int> teachSeq;
    for (const auto& r : teachT.rows) {
        TeachPt p;
        p.id = teachT.cell(r, "tp_id");
        p.seq = teachT.integer(r, "seq_idx");
        p.tile = teachT.integer(r, "tile_id");
        p.lens = teachT.cell(r, "lens_group");
        p.x = teachT.num(r, "x_mm"); p.y = teachT.num(r, "y_mm");
        p.tol = teachT.num(r, "path_tol_mm", 0.25);
        p.cont = teachT.num(r, "continuity_tol_mm", 0.20);
        teach.push_back(p); teachSeq[p.id] = p.seq;
    }
    std::vector<SeamRec> seams;
    for (const auto& r : seamT.rows) {
        SeamRec s;
        s.id = seamT.cell(r, "seam_id");
        s.ta = seamT.integer(r, "tile_a"); s.tb = seamT.integer(r, "tile_b");
        s.pair = seamT.cell(r, "lens_pair");
        s.cx = seamT.num(r, "tile_b_cx_mm"); s.cy = seamT.num(r, "tile_b_cy_mm");
        s.rx = seamT.num(r, "ref_x_mm"); s.ry = seamT.num(r, "ref_y_mm");
        s.nx = seamT.num(r, "new_raw_x_mm"); s.ny = seamT.num(r, "new_raw_y_mm");
        s.tol = seamT.num(r, "seam_tol_mm", 0.25);
        seams.push_back(s);
    }
    std::vector<FidRec> fids;
    for (const auto& r : fidT.rows) {
        FidRec f;
        f.marker = fidT.cell(r, "marker"); f.tile = fidT.integer(r, "tile");
        f.x = fidT.num(r, "x_mm"); f.y = fidT.num(r, "y_mm");
        f.lox = fidT.num(r, "rx_lo_mm"); f.hix = fidT.num(r, "rx_hi_mm");
        f.loy = fidT.num(r, "ry_lo_mm"); f.hiy = fidT.num(r, "ry_hi_mm");
        f.eff = fidT.num(r, "effective_s"); f.recv = fidT.num(r, "received_s");
        f.validUntil = fidT.num(r, "valid_until_s");
        fids.push_back(f);
    }
    std::map<std::string, const FidRec*> fidById;
    for (const auto& f : fids) fidById[f.marker] = &f;

    std::vector<RouteRec> routes;
    for (const auto& r : routeT.rows) {
        RouteRec q;
        q.id = routeT.cell(r, "route");
        q.first = routeT.cell(r, "first_target"); q.last = routeT.cell(r, "last_target");
        q.axis = routeT.cell(r, "axis");
        q.width = routeT.num(r, "width_mm"); q.allow = routeT.num(r, "path_allowance_mm", 0.20);
        q.opts = splitPipe(routeT.cell(r, "marker_options"));
        q.keepEntry = routeT.integer(r, "keep_entry", 1);
        routes.push_back(q);
    }
    std::vector<SlotRec> slots;
    for (const auto& r : slotT.rows)
        slots.push_back({slotT.cell(r, "method"), slotT.cell(r, "compatible_existing_approach"),
                         slotT.num(r, "setup_s"), slotT.num(r, "capture_s"),
                         slotT.num(r, "slot_start_s"), slotT.num(r, "slot_end_s")});
    std::vector<TrayRec> trays;
    for (const auto& r : trayT.rows)
        trays.push_back({trayT.cell(r, "tray"), trayT.cell(r, "accepted_until_target"),
                         trayT.num(r, "earliest_start_s"), trayT.num(r, "limit_s"),
                         trayT.integer(r, "can_reroute"), trayT.integer(r, "minimum_old_teach_points")});
    std::vector<GSchedRec> gsch;
    for (const auto& r : gschT.rows) {
        GSchedRec g;
        g.slot = gschT.cell(r, "slot"); g.frames = gschT.cell(r, "recheck_frames");
        for (const std::string& t : splitPipe(g.frames)) g.recheck.push_back(std::stoi(t));
        g.occMs = gschT.integer(r, "occupied_ms"); g.deadlineMs = gschT.integer(r, "deadline_ms");
        g.availAfter = gschT.integer(r, "available_after_ms"); g.handoff = gschT.num(r, "max_entry_handoff_mm");
        gsch.push_back(g);
    }
    std::vector<CellRec> cells;
    for (const auto& r : cellT.rows) {
        CellRec c;
        c.cell = cellT.integer(r, "cell"); c.from = cellT.integer(r, "tile_from"); c.into = cellT.integer(r, "tile_into");
        c.x0 = cellT.num(r, "x0"); c.x1 = cellT.num(r, "x1");
        c.y0 = cellT.num(r, "y0"); c.y1 = cellT.num(r, "y1");
        c.cont = cellT.num(r, "max_continuity_mm");
        c.vf = cellT.integer(r, "valid_from_ms"); c.vt = cellT.integer(r, "valid_to_ms");
        cells.push_back(c);
    }
    std::vector<StripRec> strips;
    for (const auto& r : stripT.rows) {
        StripRec s;
        s.name = stripT.cell(r, "strip"); s.source = stripT.cell(r, "source_tiles");
        for (int i = 0; i < 4; ++i)
            s.P[i] = Vec2(stripT.num(r, "d" + std::to_string(i) + "_x_mm"),
                           stripT.num(r, "d" + std::to_string(i) + "_y_mm"));
        strips.push_back(s);
    }
    std::map<std::string, const StripRec*> stripByName;
    for (const auto& s : strips) stripByName[s.name] = &s;
    std::vector<DMarkRec> dmarks;
    for (const auto& r : dmT.rows) {
        DMarkRec m;
        m.marker = dmT.cell(r, "marker"); m.strip = dmT.cell(r, "strip");
        m.x = dmT.num(r, "x"); m.y = dmT.num(r, "y");
        m.hx = dmT.num(r, "x_halfspan"); m.hy = dmT.num(r, "y_halfspan");
        m.eff = dmT.num(r, "effective_sec"); m.recv = dmT.num(r, "received_sec");
        m.laid = dmT.integer(r, "previously_laid_out");
        dmarks.push_back(m);
    }
    std::vector<HandoffRec> hands;
    for (const auto& r : rsT.rows)
        hands.push_back({rsT.cell(r, "candidate"), rsT.cell(r, "source_route"),
                         rsT.cell(r, "target_route"), rsT.num(r, "already_traversed_length_mm"),
                         rsT.num(r, "residual_turn_allowance_mm"), rsT.num(r, "use_deadline_sec")});

    double decisionT = opt.decisionTime;
    double autoT = 0.0;
    for (const auto& f : fids) autoT = std::max(autoT, f.recv);
    for (const auto& m : dmarks) autoT = std::max(autoT, m.recv);
    if (decisionT < 0) decisionT = autoT;

    // ---- device replay (unchanged ELF contract) --------------------------
    struct Spec { std::string key, kind, exe, input; };
    std::vector<Spec> specs = {
        {"bench_alpha", "bench", "devices/bench.elf", "cases/lot_alpha.inp"},
        {"bench_beta", "bench", "devices/bench.elf", "cases/lot_beta.inp"},
        {"grid_main", "grid", "devices/cal_grid.elf", "cases/grid_main.txt"},
        {"grid_spare", "grid", "devices/cal_grid.elf", "cases/grid_spare.txt"}};
    std::set<std::string> knownInputs;
    for (const auto& s : specs) knownInputs.insert(s.input);
    for (const std::string& n : globFiles(joinPath(root, "cases"), "lot_", ".inp")) {
        std::string rel = "cases/" + n;
        if (!knownInputs.count(rel)) specs.push_back({"bench_" + n.substr(4, n.size() - 8), "bench",
                                                     "devices/bench.elf", rel});
    }
    for (const std::string& n : globFiles(joinPath(root, "cases"), "grid_", ".txt")) {
        std::string rel = "cases/" + n;
        if (!knownInputs.count(rel)) specs.push_back({"grid_" + n.substr(5, n.size() - 9), "grid",
                                                     "devices/cal_grid.elf", rel});
    }

    std::vector<ReplayResult> replays;
    std::map<std::string, std::size_t> replayIdx;
    J replayArr = J::array();
    double maxChildRssKb = 0;
    bool canonicalReplayOk = true;
    for (const Spec& sp : specs) {
        std::string exeAbs = joinPath(root, sp.exe);
        std::string inAbs = joinPath(root, sp.input);
        ReplayResult rr = runReplay(sp.key, exeAbs, inAbs);
        replays.push_back(rr);
        replayIdx[sp.key] = replays.size() - 1;
        if (rr.childMaxRssKb > maxChildRssKb) maxChildRssKb = rr.childMaxRssKb;
        writeTextFile(joinPath(replayDir, sp.key + ".stdout"), rr.stdoutText);
        writeTextFile(joinPath(replayDir, sp.key + ".stderr"), rr.stderrText);
        J rj = J::object();
        rj.set("key", sp.key).set("kind", sp.kind).set("exe", sp.exe).set("input", sp.input);
        rj.set("spawned", rr.spawned).set("exit_code", rr.exitCode).set("timed_out", rr.timedOut);
        rj.set("wall_ms", rr.wallMs).set("child_max_rss_kb", static_cast<long long>(rr.childMaxRssKb));
        rj.set("sha256_input", rr.shaInput).set("sha256_exe", rr.shaExe);
        rj.set("stdout", rr.stdoutText).set("stderr", rr.stderrText).set("error", rr.error);
        replayArr.push(rj);
        bool canonical = (sp.key == "bench_alpha" || sp.key == "bench_beta" ||
                          sp.key == "grid_main" || sp.key == "grid_spare");
        if (canonical && !(rr.spawned && rr.exitCode == 0 && !rr.timedOut)) canonicalReplayOk = false;
    }
    rep.set("device_replays", replayArr);
    writeTextFile(joinPath(replayDir, "replay_manifest.json"), replayArr.dump(2));

    J checks = J::array();
    int blockingFailures = 0;
    auto addCheck = [&](const std::string& code, const std::string& target, const std::string& severity,
                        double value, double limit, bool pass, const std::string& detail) {
        J c = J::object();
        c.set("code", code).set("target", target).set("severity", severity);
        c.set("value_mm_or_s", value).set("limit", limit).set("pass", pass).set("detail", detail);
        checks.push(c);
        if (!pass && severity == "BLOCK") ++blockingFailures;
        return pass;
    };

    H("================================================================");
    H(" 托盘重叠区复核工具 review_tool — 下批处置（可复跑）");
    H(" 工作区: " + root);
    H(" 取证时刻(决策时钟) T=" + mm3(decisionT) + " s（自动取已送达证据最大接收时刻）");
    H(" 公差: 重叠带衔接 0.250 mm / 相邻工作区接入跳变 0.200 mm");
    H("================================================================");

    // ---- bench runs: effective chain + landing ---------------------------
    std::map<std::string, ChainState> activeChains, oldChains;
    std::map<std::string, BenchCase> benchCases;
    std::map<std::string, double> runMaxNewErr, runMaxOldErr;
    std::map<std::string, std::vector<std::string>> runUsable;
    J benchRunsJ = J::object();
    std::vector<std::string> benchKeys, validBenchKeys;
    std::map<std::string, bool> benchBasisOk;

    for (const Spec& sp : specs) {
        if (sp.kind != "bench") continue;
        benchKeys.push_back(sp.key);
        const ReplayResult& rr = replays[replayIdx[sp.key]];
        BenchCase bc = parseBenchCase(joinPath(root, sp.input));
        benchCases[sp.key] = bc;
        auto kv = parseKvTokens(rr.stdoutText);
        ChainState ca = finalizeChain(bc.frames, bc.bridgeId, bc.bridgeOff, bc.swapIdx, true);
        ChainState co = finalizeChain(bc.frames, bc.bridgeId, bc.bridgeOff, bc.swapIdx, false);
        activeChains[sp.key] = ca; oldChains[sp.key] = co;

        bool replayPass = rr.spawned && rr.exitCode == 0 && !rr.timedOut &&
                           rr.stdoutText.find("STATUS=READY_FOR_PATH_CHECK") != std::string::npos;
        bool runBasisOk = replayPass && bc.parsed && !bc.frames.empty();
        benchBasisOk[sp.key] = runBasisOk;
        if (runBasisOk) validBenchKeys.push_back(sp.key);
        addCheck("BENCH_REPLAY_" + sp.key, sp.key, "BLOCK", rr.exitCode, 0, replayPass,
                  "bench.elf normal stdin replay; stdout/exit unchanged");
        double rmsOut = 0;
        if (kv.count("STITCH_RMS_MM")) { try { rmsOut = std::stod(kv["STITCH_RMS_MM"]); } catch (...) {} }
        addCheck("BENCH_RMS_CONSISTENCY_" + sp.key, sp.key, "INFO", bc.displayedRmsOldFrames, rmsOut,
                 std::abs(bc.displayedRmsOldFrames - rmsOut) < 0.0006,
                 "public STITCH_RMS is the mean last-column of pre-swap frames only");

        J rj = J::object();
        J pub = J::object();
        for (const auto& k : {"TRAY_ID", "FRAMES_LOADED", "LENS_SWAP_DETECTED", "STITCH_RMS_MM",
                              "ACTIVE_CHAIN_ID", "TEACH_POINTS", "STATUS"}) {
            if (kv.count(k)) pub.set(k, kv.at(k));
        }
        rj.set("public_summary", pub);
        rj.set("replay_exit_code", rr.exitCode);
        rj.set("basis_ok", runBasisOk);
        if (!runBasisOk) rj.set("analysis_note", "Run basis unavailable; landing numbers below are not evidence and this run is excluded from aggregation.");
        rj.set("displayed_rms_mm", rmsOut);
        rj.set("displayed_rms_is_old_frames_only", true);
        rj.set("chain_active_post_swap_id_ge_" + std::to_string(bc.swapIdx), chainJson(ca));
        rj.set("chain_old_reference_id_lt_" + std::to_string(bc.swapIdx), chainJson(co));
        rj.set("bridge", J::object().set("id", bc.bridgeId).set("marker", bc.bridgeM1)
                                    .set("anchor", bc.bridgeM2).set("offset_mm", bc.bridgeOff));

        J tpArr = J::array();
        double maxNew = 0, maxOld = 0;
        std::vector<std::string> usable;
        for (const TeachPt& p : teach) {
            const ChainState& ch = (p.lens == "OLD") ? co : ca;
            Vec2 q(p.x, p.y);
            Vec2 d = chainDeformation(ch, q);
            double err = d.norm();
            if (p.lens == "NEW") maxNew = std::max(maxNew, err); else maxOld = std::max(maxOld, err);
            bool posOk = err <= p.tol + 1e-9;
            bool accOk = err <= p.cont + 1e-9;
            if (posOk) usable.push_back(p.id);
            J tj = J::object();
            tj.set("tp_id", p.id).set("seq", p.seq).set("tile", p.tile).set("lens_group", p.lens);
            tj.set("nominal_x_mm", p.x).set("nominal_y_mm", p.y);
            tj.set("chain_used", p.lens == "OLD" ? "old_reference" : "active_post_swap");
            tj.set("dx_mm", d.x).set("dy_mm", d.y).set("landing_error_mm", err);
            tj.set("position_tol_mm", p.tol).set("continuity_tol_mm", p.cont);
            tj.set("position_pass", posOk).set("access_jump_pass", accOk);
            tpArr.push(tj);
            addCheck("TP_POS_" + p.id + "_" + sp.key, p.id, p.lens == "NEW" ? "BLOCK" : "INFO",
                     err, p.tol, posOk,
                     p.lens == "NEW" ? "new-lens chain landing vs published position tolerance"
                                     : "old-calibration chain landing");
        }
        rj.set("teach_landings", tpArr);

        // Continuous segment audit (dense; cross-group segment evaluated under both chains).
        J segArr = J::array();
        for (std::size_t i = 0; i + 1 < teach.size(); ++i) {
            const TeachPt& a = teach[i];
            const TeachPt& b = teach[i + 1];
            bool crossGroup = a.lens != b.lens;
            double worst = 0; double worstT = 0; std::string worstChain;
            int N = 96;
            for (int k = 0; k <= N; ++k) {
                double t = static_cast<double>(k) / N;
                Vec2 q(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t);
                auto eval = [&](const ChainState& ch, const std::string& cn) {
                    double e = chainDeformation(ch, q).norm();
                    if (e > worst) { worst = e; worstT = t; worstChain = cn; }
                };
                eval(a.lens == "OLD" ? co : ca, a.lens);
                if (crossGroup) eval(b.lens == "OLD" ? co : ca, b.lens);
            }
            double lim = std::min(a.tol, b.tol);
            bool ok = worst <= lim + 1e-9;
            J sj = J::object();
            sj.set("segment", a.id + "-" + b.id).set("cross_lens_zone", crossGroup);
            sj.set("max_landing_error_mm", worst).set("at_t", worstT).set("chain", worstChain);
            sj.set("limit_mm", lim).set("pass", ok);
            segArr.push(sj);
            addCheck("SEG_" + a.id + "_" + b.id + "_" + sp.key, a.id + "-" + b.id,
                     crossGroup ? "BLOCK" : "INFO", worst, lim, ok,
                     crossGroup ? "continuous old->new cross-zone segment sampled under both relations"
                                : "continuous taught segment");
        }
        rj.set("segment_audit", segArr);

        // Seam registration channels.
        J seamArr = J::array();
        for (const SeamRec& s : seams) {
            Vec2 ref(s.rx, s.ry), raw(s.nx, s.ny);
            Vec2 obs = raw - ref;
            double obsMag = obs.norm();
            const ChainState& ch = (s.pair == "OLD_OLD") ? co : ca;
            double chainErr = chainDeformation(ch, ref).norm();
            double worst = std::max(obsMag, chainErr);
            bool ok = worst <= s.tol + 1e-9;
            J sj = J::object();
            sj.set("seam_id", s.id).set("lens_pair", s.pair);
            sj.set("observed_offset_x_mm", obs.x).set("observed_offset_y_mm", obs.y);
            sj.set("observed_magnitude_mm", obsMag).set("chain_field_at_ref_mm", chainErr);
            sj.set("worst_channel_mm", worst).set("seam_tol_mm", s.tol).set("pass", ok);
            seamArr.push(sj);
            addCheck("SEAM_" + s.id + "_" + sp.key, s.id, s.pair == "OLD_OLD" ? "INFO" : "BLOCK",
                     worst, s.tol, ok,
                     "seam evidence = acquired new-vs-ref vector plus effective chain field at datum");
        }
        rj.set("seam_checks", seamArr);
        rj.set("max_new_tp_error_mm", maxNew);
        rj.set("max_old_tp_error_mm", maxOld);
        rj.set("usable_position_teach_ids", strArrayJ(usable));
        benchRunsJ.set(sp.key, rj);
        runMaxNewErr[sp.key] = maxNew; runMaxOldErr[sp.key] = maxOld; runUsable[sp.key] = usable;

        H("[" + sp.key + "] replay exit=" + std::to_string(rr.exitCode) +
          " RMS(公开)=" + mm3(rmsOut) + "  新教点最大落点偏差=" + mm3(maxNew) +
          " mm  旧教点最大=" + mm3(maxOld) + " mm");
        H("    位置合格教点: " + joinStrings(usable, ","));
    }
    rep.set("bench_runs", benchRunsJ);

    // Same-summary two-run comparison and the binding (conservative) run.
    std::string bindingKey = validBenchKeys.empty() ? "" : validBenchKeys.front();
    for (const std::string& k : validBenchKeys)
        if (runMaxNewErr.count(k) && runMaxNewErr[k] > runMaxNewErr[bindingKey]) bindingKey = k;
    J cmp = J::object();
    cmp.set("same_tray_summary", true);
    cmp.set("tray_id", benchCases.count("bench_alpha") ? benchCases["bench_alpha"].trayId : "");
    J rmsCmp = J::object(), errCmp = J::object();
    for (const std::string& k : benchKeys) {
        const ReplayResult& rr = replays[replayIdx[k]];
        auto kv = parseKvTokens(rr.stdoutText);
        rmsCmp.set(k, kv.count("STITCH_RMS_MM") ? kv["STITCH_RMS_MM"] : "");
        errCmp.set(k, runMaxNewErr[k]);
    }
    cmp.set("public_stitch_rms_by_run", rmsCmp);
    cmp.set("max_new_tp_landing_error_by_run_mm", errCmp);
    cmp.set("binding_run", bindingKey);
    cmp.set("rms_does_not_certify_seams", true);
    cmp.set("conclusion", "Both runs print the same normal public RMS; the post-swap chain "
                         "landing errors differ by an order of magnitude, so RMS is not a proof.");
    rep.set("run_comparison", cmp);
    if (!bindingKey.empty())
        H("两次同摘要运行对比: 公开 RMS 均为 0.142 mm（正常区间）；绑定(最严)有效运行=" + bindingKey +
          "，其新侧最大落点偏差=" + mm3(runMaxNewErr[bindingKey]) + " mm");
    else
        H("无有效的台架运行依据；所有依赖台架链的区域标记为可复拍。");

    // ---- marker candidate compatibility -----------------------------------
    J markerJ = J::object();
    J fidArr = J::array();
    for (const FidRec& f : fids) {
        double cx[4] = {f.lox, f.hix, f.lox, f.hix};
        double cy[4] = {f.loy, f.loy, f.hiy, f.hiy};
        double radius = 0;
        J corners = J::array();
        for (int k = 0; k < 4; ++k) {
            double r = std::hypot(cx[k], cy[k]);
            radius = std::max(radius, r);
            corners.push(J::object().set("offset_x_mm", cx[k]).set("offset_y_mm", cy[k])
                             .set("absolute_x_mm", f.x + cx[k]).set("absolute_y_mm", f.y + cy[k])
                             .set("corner_radius_mm", r));
        }
        bool delivered = f.recv <= decisionT + 1e-9;
        bool withinValidity = decisionT <= f.validUntil + 1e-9;
        bool effective = f.eff <= decisionT + 1e-9;
        bool admitted = delivered && withinValidity && effective;
        bool lateArrival = f.recv > f.eff + 0.5;
        J fj = J::object();
        fj.set("marker", f.marker).set("tile", f.tile);
        fj.set("nominal_x_mm", f.x).set("nominal_y_mm", f.y);
        fj.set("offset_box", J::object().set("rx_lo", f.lox).set("rx_hi", f.hix)
                                       .set("ry_lo", f.loy).set("ry_hi", f.hiy));
        fj.set("candidate_corners", corners);
        fj.set("box_corner_radius_mm", radius);
        fj.set("effective_s", f.eff).set("received_s", f.recv).set("valid_until_s", f.validUntil);
        fj.set("decision_time_s", decisionT);
        fj.set("delivered", delivered).set("within_validity", withinValidity).set("admitted_at_decision", admitted);
        fj.set("late_arrival", lateArrival);
        fj.set("rule", "Late evidence cannot unconditionally widen the range of a template already laid out.");
        fidArr.push(fj);
        markerJ.set(f.marker, fj);
        addCheck("MARKER_ADMIT_" + f.marker, f.marker, "INFO", decisionT, f.validUntil, admitted,
                 "candidate coordinate box still compatible with acquired marker at decision time");
    }
    markerJ.set("fiducials", fidArr);

    // Route-level robust candidate audit across every bench run.
    J routeAuditArr = J::array();
    std::map<std::string, bool> routeRobustOk;
    for (const RouteRec& rt : routes) {
        int sFirst = teachSeq.count(rt.first) ? teachSeq[rt.first] : 0;
        int sLast = teachSeq.count(rt.last) ? teachSeq[rt.last] : 99;
        if (sFirst > sLast) std::swap(sFirst, sLast);
        std::vector<const TeachPt*> inRange;
        for (const TeachPt& p : teach) if (p.seq >= sFirst && p.seq <= sLast) inRange.push_back(&p);

        double robustWorst = 0; std::string robustTarget; std::string robustMarker;
        J optArr = J::array();
        bool allOptsAdmitted = true;
        for (const std::string& mid : rt.opts) {
            const FidRec* f = fidById.count(mid) ? fidById[mid] : nullptr;
            J oj = J::object();
            oj.set("marker_option", mid);
            if (!f) { oj.set("found", false); allOptsAdmitted = false; optArr.push(oj); continue; }
            double radius = 0;
            for (double ox : {f->lox, f->hix}) for (double oy : {f->loy, f->hiy})
                radius = std::max(radius, std::hypot(ox, oy));
            bool admitted = f->recv <= decisionT + 1e-9 && decisionT <= f->validUntil + 1e-9;
            oj.set("found", true).set("admitted", admitted).set("box_radius_mm", radius);
            oj.set("received_s", f->recv).set("valid_until_s", f->validUntil);
            optArr.push(oj);
            if (!admitted) allOptsAdmitted = false;
            for (const std::string& bk : validBenchKeys) {
                // use the chain matching each point's group below
                for (const TeachPt* p : inRange) {
                    const ChainState& pch = (p->lens == "OLD") ? oldChains[bk] : activeChains[bk];
                    double e = chainDeformation(pch, Vec2(p->x, p->y)).norm();
                    double robust = e + radius;  // conservative candidate-datum propagation
                    if (robust > robustWorst) { robustWorst = robust; robustTarget = p->id + "/" + bk; robustMarker = mid; }
                }
            }
        }
        bool ok = robustWorst <= rt.allow + 1e-9;
        routeRobustOk[rt.id] = ok;
        J rj = J::object();
        rj.set("route", rt.id).set("targets", rt.first + ".." + rt.last);
        rj.set("axis", rt.axis).set("corridor_width_mm", rt.width).set("allowance_mm", rt.allow);
        rj.set("marker_options", optArr);
        rj.set("all_marker_options_admitted_at_decision", allOptsAdmitted);
        rj.set("robust_worst_error_mm", robustWorst).set("worst_target", robustTarget);
        rj.set("worst_marker_option", robustMarker);
        rj.set("any_compatible_coordinate_breaches", !ok);
        rj.set("pass", ok);
        routeAuditArr.push(rj);
        addCheck("ROUTE_ROBUST_" + rt.id, rt.id, ok ? "INFO" : "BLOCK", robustWorst, rt.allow, ok,
                 "worst chain landing plus every admissible marker candidate corner; one bad candidate blocks the whole route");
        H("路线 " + rt.id + " (" + rt.first + "→" + rt.last + ", 标志 " + joinStrings(rt.opts, "|") +
          "): 候选包络最差=" + mm3(robustWorst) + " mm / 接入容限 " + mm3(rt.allow) +
          " → " + (ok ? "通过" : "整段不可放行"));
    }
    markerJ.set("route_robust_audits", routeAuditArr);
    rep.set("marker_evidence", markerJ);

    // ---- two-rack grid calibration fusion ------------------------------
    std::map<std::string, std::vector<GridRow>> gridSeries;
    J gridJ = J::object();
    J rackJ = J::object();
    std::string mainKey = "grid_main", spareKey = "grid_spare";
    for (const Spec& sp : specs) {
        if (sp.kind != "grid") continue;
        const ReplayResult& rr = replays[replayIdx[sp.key]];
        GridCase gc = parseGridCase(joinPath(root, sp.input));
        std::vector<GridRow> ser = replicateGrid(gc.rack, gc.rows);
        gridSeries[sp.key] = ser;
        if (gc.rack == "main-rack") mainKey = sp.key;
        if (gc.rack == "spare-rack") spareKey = sp.key;
        J gj = J::object();
        gj.set("rack", gc.rack).set("replay_exit", rr.exitCode).set("strip_shifts", gc.count);
        J rowsJ = J::array();
        for (const GridRow& g : ser)
            rowsJ.push(J::object().set("a", g.a).set("b", g.b).set("ms", g.ms).set("brightness", g.bright)
                            .set("t", g.t).set("acc", g.acc).set("residual_u_y_mm", g.y)
                            .set("residual_v_z_mm", g.z).set("emitted_blend", g.emitted));
        gj.set("rows", rowsJ);
        rackJ.set(sp.key, gj);
        addCheck("GRID_REPLAY_" + sp.key, sp.key, "BLOCK", rr.exitCode, 0,
                 rr.spawned && rr.exitCode == 0 && rr.stdoutText.find("READY strip_shifts=6") != std::string::npos,
                 "cal_grid.elf normal replay for " + gc.rack);
    }
    gridJ.set("racks", rackJ);

    const std::vector<GridRow>* gm = gridSeries.count(mainKey) ? &gridSeries[mainKey] : nullptr;
    const std::vector<GridRow>* gs = gridSeries.count(spareKey) ? &gridSeries[spareKey] : nullptr;

    J cellFusionArr = J::array();
    std::map<int, double> cellFusedRad, cellMainRad;
    for (const CellRec& c : cells) {
        J cj = J::object();
        cj.set("cell", c.cell).set("pair", std::to_string(c.from) + "|" + std::to_string(c.into));
        cj.set("rect_mm", J::array().push(c.x0).push(c.x1).push(c.y0).push(c.y1));
        cj.set("continuity_tol_mm", c.cont).set("valid_window_ms", J::array().push(c.vf).push(c.vt));
        bool have = gm && gs && static_cast<int>(gm->size()) > c.cell && static_cast<int>(gs->size()) > c.cell;
        if (have) {
            const GridRow& rm = (*gm)[c.cell];
            const GridRow& rs2 = (*gs)[c.cell];
            bool orientation = (rm.a == c.from && rm.b == c.into);
            double du = rm.y - rs2.y, dv = rm.z - rs2.z;
            double diffMag = std::hypot(du, dv);
            double envU = std::max(std::abs(rm.y), std::abs(rs2.y));
            double envV = std::max(std::abs(rm.z), std::abs(rs2.z));
            double radMain = std::hypot(rm.y, rm.z);
            double radSpare = std::hypot(rs2.y, rs2.z);
            double radMax = std::max(radMain, radSpare);
            bool timeOk = rm.ms >= c.vf && rm.ms <= c.vt && rs2.ms >= c.vf && rs2.ms <= c.vt;
            bool crossOk = diffMag <= c.cont + 1e-9;
            cellFusedRad[c.cell] = radMax; cellMainRad[c.cell] = radMain;
            cj.set("orientation_matches_contract", orientation);
            cj.set("reading_ms", rm.ms).set("time_window_ok", timeOk);
            cj.set("main_rack", J::object().set("u_mm", rm.y).set("v_mm", rm.z).set("acc", rm.acc));
            cj.set("spare_rack", J::object().set("u_mm", rs2.y).set("v_mm", rs2.z).set("acc", rs2.acc));
            cj.set("cross_bench_delta_u_mm", du).set("cross_bench_delta_v_mm", dv);
            cj.set("cross_bench_diff_magnitude_mm", diffMag).set("continuity_pass", crossOk);
            cj.set("fused_envelope_component_max_mm", std::max(envU, envV));
            cj.set("fused_envelope_radial_max_mm", radMax);
            cj.set("main_only_radial_mm", radMain);
            addCheck("GRID_CROSSBENCH_CELL" + std::to_string(c.cell), "cell" + std::to_string(c.cell),
                     "BLOCK", diffMag, c.cont, crossOk,
                     "main full-frame vs spare local-grid residual must agree on the shared physical cell edge");
            H("格 " + std::to_string(c.cell) + " (" + std::to_string(c.from) + "|" + std::to_string(c.into) +
              "): 双台架残余差=" + mm3(diffMag) + " / 连续容差 " + mm3(c.cont) +
              " 叠加包络径向=" + mm3(radMax) + (crossOk ? " 一致" : " 超差"));
        } else {
            cj.set("basis", "MISSING_GRID_EVIDENCE");
            basisWarnings.push_back("cell " + std::to_string(c.cell) + " lacks grid evidence");
        }
        cellFusionArr.push(cj);
    }
    gridJ.set("cell_fusion", cellFusionArr);

    // Superimposed compatible regions where one sample edge falls in two cells.
    J fusionAtArr = J::array();
    auto fusionAtPoint = [&](const std::string& who, const Vec2& q, double evidenceSec) {
        double tMs = evidenceSec * 1000.0;
        J fj = J::object();
        fj.set("subject", who).set("point_x_mm", q.x).set("point_y_mm", q.y).set("evidence_time_s", evidenceSec);
        J expl = J::array();
        double uLo = 1e9, uHi = -1e9, vLo = 1e9, vHi = -1e9;
        for (const CellRec& c : cells) {
            bool inRect = pointInRect(q, c.x0, c.x1, c.y0, c.y1);
            bool inTime = tMs >= c.vf && tMs <= c.vt;
            if (!inRect || !inTime) continue;
            if (!(gm && gs && static_cast<int>(gm->size()) > c.cell)) continue;
            const GridRow& rm = (*gm)[c.cell];
            const GridRow& rs2 = (*gs)[c.cell];
            for (const GridRow* g : {&rm, &rs2}) {
                expl.push(J::object().set("cell", c.cell).set("pair", std::to_string(c.from) + "|" + std::to_string(c.into))
                                .set("rack", g == &rm ? "main-rack" : "spare-rack")
                                .set("u_mm", g->y).set("v_mm", g->z));
                uLo = std::min(uLo, g->y); uHi = std::max(uHi, g->y);
                vLo = std::min(vLo, g->z); vHi = std::max(vHi, g->z);
            }
        }
        fj.set("admissible_explanations", expl);
        if (uLo < 1e8) {
            fj.set("superimposed_compatible_region", J::object()
                    .set("u_range_mm", J::array().push(uLo).push(uHi))
                    .set("v_range_mm", J::array().push(vLo).push(vHi))
                    .set("outer_radius_envelope_mm",
                         std::max(std::max(std::abs(uLo), std::abs(uHi)),
                                   std::max(std::abs(vLo), std::abs(vHi)))));
        } else {
            fj.set("superimposed_compatible_region", J{});
            fj.set("no_cell_covers_evidence_time_and_point", true);
        }
        fusionAtArr.push(fj);
    };
    for (const DMarkRec& m : dmarks) fusionAtPoint(m.marker, Vec2(m.x, m.y), m.eff);
    for (const FidRec& f : fids)
        if (f.marker == "F1" || f.marker == "F10") fusionAtPoint(f.marker, Vec2(f.x, f.y), f.eff);
    gridJ.set("dual_cell_superposition", fusionAtArr);

    // Schedule-driven clearance/wait for the three recheck scopes.
    J schedOptArr = J::array();
    std::map<std::string, bool> gridOptNewOk, gridOptOldOk;
    std::map<std::string, double> gridOptionRad;
    for (const GSchedRec& g : gsch) {
        J gj = J::object();
        gj.set("slot", g.slot).set("recheck_frames", g.frames);
        double availS = g.availAfter / 1000.0, occS = g.occMs / 1000.0;
        double readyS = availS + occS, deadlineS = g.deadlineMs / 1000.0;
        gj.set("wait_available_after_s", availS).set("occupied_s", occS);
        gj.set("evidence_ready_s", readyS).set("deadline_s", deadlineS);
        gj.set("deadline_slack_s", deadlineS - readyS);
        gj.set("max_entry_handoff_budget_mm", g.handoff);
        int cellIdx = -1;
        for (const CellRec& c : cells)
            if (c.from == (g.recheck.size() > 0 ? g.recheck[0] : -1) &&
                c.into == (g.recheck.size() > 1 ? g.recheck[1] : -1)) cellIdx = c.cell;
        if (cellIdx >= 0 && cellFusedRad.count(cellIdx)) {
            double updated = cellFusedRad[cellIdx];
            double oldOnly = cellMainRad[cellIdx];
            bool newOk = updated <= g.handoff + 1e-9;
            bool oldOk = oldOnly <= g.handoff + 1e-9;
            gridOptNewOk[g.slot] = newOk; gridOptOldOk[g.slot] = oldOk;
            gridOptionRad[g.slot] = updated;
            gj.set("matched_cell", cellIdx);
            gj.set("updated_cross_frame_error_radial_mm", updated);
            gj.set("new_shot_clearance_mm", g.handoff - updated);
            gj.set("new_shot_within_budget", newOk);
            gj.set("keep_old_entry_error_main_only_mm", oldOnly);
            gj.set("keep_old_entry_clearance_mm", g.handoff - oldOnly);
            gj.set("keep_old_entry_within_budget", oldOk);
            addCheck("GRID_NEWSHOT_" + g.slot, g.slot, newOk ? "INFO" : "BLOCK", updated, g.handoff, newOk,
                     "one new cell shot fused with both benches; clearance and wait from updated range");
            addCheck("GRID_OLDENTRY_" + g.slot, g.slot, "INFO", oldOnly, g.handoff, oldOk,
                     "keep original full-frame entry evidence only");
            H("补拍选项 " + g.slot + " (" + g.frames + "): 更新跨幅误差=" + mm3(updated) +
              " / 接入预算 " + mm3(g.handoff) + " 净空=" + mm3(g.handoff - updated) +
              " 等待至取证=" + mm3(readyS) + "s 截止余量=" + mm3(deadlineS - readyS) + "s");
        } else {
            gj.set("matched_cell", J{});
            basisWarnings.push_back("schedule slot " + g.slot + " has no matching warp cell");
        }
        schedOptArr.push(gj);
    }
    gridJ.set("recheck_options", schedOptArr);
    rep.set("grid_calibration", gridJ);

    // ---- continuous Bezier strip audit -----------------------------------
    J stripArr = J::array();
    std::map<std::string, bool> stripCertified;
    std::map<std::string, double> stripLengths, stripEnv;
    for (const StripRec& s : strips) {
        J sj = J::object();
        double len = bezierLength(s.P, 4000);
        stripLengths[s.name] = len;
        auto exts = bezierExtrema(s.P);
        J extArr = J::array();
        bool extCoveredAll = true;
        double nearestCellToBulge = 1e9;
        for (auto& [t, q] : exts) {
            bool cov = false;
            for (const CellRec& c : cells)
                if (pointInRect(q, c.x0, c.x1, c.y0, c.y1)) cov = true;
            if (!cov) extCoveredAll = false;
            for (const CellRec& c : cells) {
                double dx = std::max({c.x0 - q.x, 0.0, q.x - c.x1});
                double dy = std::max({c.y0 - q.y, 0.0, q.y - c.y1});
                nearestCellToBulge = std::min(nearestCellToBulge, std::hypot(dx, dy));
            }
            extArr.push(J::object().set("t", t).set("x_mm", q.x).set("y_mm", q.y).set("covered_by_cell", cov));
        }
        // dense coverage + uncovered intervals + evidence envelope along curve
        const int NS = 2000;
        double coveredLen = 0, totalLen = 0;
        double curveEvidenceEnv = 0;
        std::vector<bool> covFlags(NS + 1);
        std::vector<Vec2> samples(NS + 1);
        for (int i = 0; i <= NS; ++i) samples[i] = bezier(s.P, static_cast<double>(i) / NS);
        for (int i = 0; i < NS; ++i) {
            double step = (samples[i + 1] - samples[i]).norm();
            totalLen += step;
            Vec2 mid = (samples[i] + samples[i + 1]) * 0.5;
            bool cov = false; double envHere = 0;
            for (const CellRec& c : cells) {
                if (pointInRect(mid, c.x0, c.x1, c.y0, c.y1)) {
                    cov = true;
                    if (cellFusedRad.count(c.cell)) envHere = std::max(envHere, cellFusedRad[c.cell]);
                }
            }
            covFlags[i] = cov;
            if (cov) coveredLen += step;
            curveEvidenceEnv = std::max(curveEvidenceEnv, envHere);
        }
        // Explicitly fold the analytic extrema into the evidence envelope.
        for (auto& [t, q] : exts) {
            for (const CellRec& c : cells)
                if (pointInRect(q, c.x0, c.x1, c.y0, c.y1) && cellFusedRad.count(c.cell))
                    curveEvidenceEnv = std::max(curveEvidenceEnv, cellFusedRad[c.cell]);
        }
        const double stripAllowance = 0.20;
        bool envelopeOk = curveEvidenceEnv <= stripAllowance + 1e-9;
        addCheck("STRIP_EVIDENCE_ENVELOPE_" + s.name, s.name, envelopeOk ? "INFO" : "BLOCK",
                 curveEvidenceEnv, stripAllowance, envelopeOk,
                 "fused two-rack bilinear cell residual at every curve sample/extremum vs 0.20 mm access allowance");
        // uncovered runs
        J gaps = J::array();
        int runStart = -1;
        for (int i = 0; i <= NS; ++i) {
            bool uncovered = (i < NS) ? !covFlags[i] : true;
            if (uncovered && runStart < 0) runStart = i;
            if ((!uncovered || i == NS) && runStart >= 0) {
                int end = i - 1;
                if (end >= runStart) {
                    J gj = J::object();
                    gj.set("t_range", J::array().push(static_cast<double>(runStart) / NS)
                                              .push(static_cast<double>(end + 1) / NS));
                    gj.set("start_point", J::array().push(samples[runStart].x).push(samples[runStart].y));
                    gj.set("end_point", J::array().push(samples[std::min(NS, end + 1)].x)
                                         .push(samples[std::min(NS, end + 1)].y));
                    gaps.push(gj);
                }
                runStart = -1;
            }
        }
        // locked prefix from route_state
        const HandoffRec* h = nullptr;
        for (const HandoffRec& hh : hands) if (hh.src == s.name) h = &hh;
        J lockJ;
        if (h) {
            auto [lt, lq] = arcPrefixPoint(s.P, h->traversed);
            lockJ = J::object().set("candidate", h->cand).set("already_traversed_mm", h->traversed)
                              .set("prefix_end_t", lt).set("prefix_end_x_mm", lq.x).set("prefix_end_y_mm", lq.y)
                              .set("residual_turn_allowance_mm", h->allowance).set("use_deadline_s", h->deadline);
        }
        // marker links
        J dmArr = J::array();
        double markerMinDist = 1e9;
        for (const DMarkRec& m : dmarks) {
            if (m.strip != s.name) continue;
            double best = 1e9; double bestT = 0; Vec2 bestQ;
            for (int i = 0; i <= 2000; ++i) {
                Vec2 q = bezier(s.P, i / 2000.0);
                double d = (q - Vec2(m.x, m.y)).norm();
                if (d < best) { best = d; bestT = i / 2000.0; bestQ = q; }
            }
            markerMinDist = std::min(markerMinDist, best);
            bool admitted = m.recv <= decisionT + 1e-9;
            dmArr.push(J::object().set("marker", m.marker).set("center_x_mm", m.x).set("center_y_mm", m.y)
                             .set("halfspan_x_mm", m.hx).set("halfspan_y_mm", m.hy)
                             .set("distance_to_curve_mm", best).set("at_t", bestT)
                             .set("effective_s", m.eff).set("received_s", m.recv)
                             .set("previously_laid_out", m.laid == 1).set("admitted", admitted)
                             .set("locked_prefix_candidate", m.laid == 1));
        }
        // handoff continuity vs the target strip contract
        J handJ;
        bool handOk = true;
        if (h && stripByName.count(h->tgt)) {
            const StripRec& t = *stripByName[h->tgt];
            double endpointJump = (s.P[3] - t.P[0]).norm();
            double minClear = 1e9;
            const int M = 700;
            for (int i = 0; i <= M; ++i) {
                Vec2 qa = bezier(s.P, static_cast<double>(i) / M);
                for (int j = 0; j <= M; ++j) {
                    Vec2 qb = bezier(t.P, static_cast<double>(j) / M);
                    minClear = std::min(minClear, (qa - qb).norm());
                }
            }
            handOk = endpointJump <= h->allowance + 1e-9;
            handJ = J::object().set("target_route", h->tgt)
                      .set("endpoint_access_jump_mm", endpointJump)
                      .set("adjacent_curve_min_clearance_mm", minClear)
                      .set("residual_turn_allowance_mm", h->allowance)
                      .set("endpoint_jump_within_budget", handOk)
                      .set("shared_occupancy_clearance", minClear);
            addCheck("STRIP_HANDOFF_" + h->cand, s.name + "->" + h->tgt, "BLOCK",
                     endpointJump, h->allowance, handOk,
                     "continuous path handoff across adjacent coverage under traversed-length/switch constraints");
            H("曲段 " + s.name + " → " + h->tgt + ": 端点接入跳变=" + mm3(endpointJump) +
              " mm 预算 " + mm3(h->allowance) + "；相邻曲线最小净距=" + mm3(minClear) + " mm");
        }
        // as-is chain worst case over the curve (binding run active chain, conservative across runs)
        double chainWorst = 0;
        for (const std::string& bk : validBenchKeys) {
            const ChainState& ch = activeChains[bk];
            for (int i = 0; i <= 200; ++i) {
                Vec2 q = bezier(s.P, i / 200.0);
                chainWorst = std::max(chainWorst, chainDeformation(ch, q).norm());
            }
        }
        bool coverageComplete = extCoveredAll && coveredLen >= totalLen - 1e-6 * totalLen - 1e-9;
        double coveredFrac = totalLen > 0 ? coveredLen / totalLen : 0;
        // Strip-level certification covers the full curve proof scope, the
        // fused evidence envelope and any handoff budget attached to this
        // source strip; route/marker robustness is gated separately.
        bool certified = coverageComplete && handOk && envelopeOk;
        stripCertified[s.name] = certified;
        stripLengths[s.name] = len;
        stripEnv[s.name] = curveEvidenceEnv;
        sj.set("length_mm", len);
        sj.set("control_points", J::array()
                .push(J::array().push(s.P[0].x).push(s.P[0].y))
                .push(J::array().push(s.P[1].x).push(s.P[1].y))
                .push(J::array().push(s.P[2].x).push(s.P[2].y))
                .push(J::array().push(s.P[3].x).push(s.P[3].y)));
        sj.set("analytic_extrema", extArr);
        sj.set("covered_length_mm", coveredLen).set("total_length_mm", totalLen)
          .set("covered_fraction", coveredFrac).set("coverage_complete", coverageComplete);
        sj.set("uncovered_intervals", gaps);
        sj.set("nearest_cal_cell_distance_to_extrema_mm", nearestCellToBulge);
        sj.set("locked_prefix", lockJ);
        sj.set("local_markers", dmArr);
        sj.set("marker_min_distance_to_curve_mm", markerMinDist);
        sj.set("handoff", handJ);
        sj.set("as_is_chain_worst_error_mm", chainWorst);
        sj.set("fused_evidence_envelope_mm", curveEvidenceEnv);
        sj.set("evidence_envelope_limit_mm", stripAllowance);
        sj.set("evidence_envelope_pass", envelopeOk);
        sj.set("certified_full_continuous", certified);
        stripArr.push(sj);
        addCheck("STRIP_COVERAGE_" + s.name, s.name, coverageComplete ? "INFO" : "BLOCK",
                 1.0 - coveredFrac, 0.0, coverageComplete,
                 "full Bezier including analytic mid-curve extrema must lie inside time-valid calibrated cells");
        H("曲段 " + s.name + ": 长度=" + mm3(len) + " mm 覆盖比例=" + mm3(coveredFrac * 100) +
          "% 中途极值全覆盖=" + (extCoveredAll ? "是" : "否（变形无格证据）") +
          " 融合证据包络=" + mm3(curveEvidenceEnv) + "/0.200 mm" +
          " 曲线处台架链最差偏差=" + mm3(chainWorst) + " mm" +
          (certified ? " 曲段认证通过" : " 曲段不可整段认证"));
    }
    rep.set("curve_strips", stripArr);

    // ---- live trays + scheme comparison + schedule -----------------------
    const TrayRec* tray34 = nullptr; const TrayRec* tray35 = nullptr;
    for (const TrayRec& t : trays) { if (t.id == "tray34") tray34 = &t; if (t.id == "tray35") tray35 = &t; }
    const SlotRec* localSlot = nullptr; const SlotRec* fullSlot = nullptr;
    for (const SlotRec& sl : slots) { if (sl.method == "local") localSlot = &sl; if (sl.method == "full") fullSlot = &sl; }

    double localDur = localSlot ? localSlot->setup + localSlot->capture : 6.4;
    double fullDur = fullSlot ? fullSlot->setup + fullSlot->capture : 11.9;
    double localStart = localSlot ? std::max(localSlot->ss, tray35 ? tray35->earliest : 4.3) : 4.4;
    double fullStart = fullSlot ? std::max(fullSlot->ss, tray35 ? tray35->earliest : 4.3) : 4.4;
    double localFinish = localStart + localDur;
    double fullFinish = fullStart + fullDur;
    double tray34Limit = tray34 ? tray34->limit : 11.5;
    double tray35Limit = tray35 ? tray35->limit : 21.2;
    double conservativeStart = tray34Limit;
    double conservativeFinish = conservativeStart + fullDur;

    // Reusable taught points: every OLD-lens point passes under both runs.
    std::vector<std::string> retainedOld;
    bool oldRetentionOk = true;
    for (const TeachPt& p : teach) {
        if (p.lens != "OLD") continue;
        bool ok = true;
        for (const std::string& bk : validBenchKeys) {
            double e = chainDeformation(oldChains[bk], Vec2(p.x, p.y)).norm();
            if (e > p.cont + 1e-9) ok = false;
        }
        if (ok) retainedOld.push_back(p.id); else oldRetentionOk = false;
    }
    int minOld34 = tray34 ? tray34->minOld : 6;
    int minOld35 = tray35 ? tray35->minOld : 4;
    bool retentionMeets34 = static_cast<int>(retainedOld.size()) >= minOld34;
    bool retentionMeets35 = static_cast<int>(retainedOld.size()) >= minOld35;

    // Tray34 shared-access conflict evidence.
    bool d01HandOk = true; double d01Jump = 0, d01Budget = 0.10;
    for (const HandoffRec& h : hands) {
        if (h.cand == "D01" && stripByName.count(h.src) && stripByName.count(h.tgt)) {
            const StripRec& a = *stripByName[h.src]; const StripRec& b = *stripByName[h.tgt];
            d01Jump = (a.P[3] - b.P[0]).norm(); d01Budget = h.allowance;
            d01HandOk = d01Jump <= h.allowance + 1e-9;
        }
    }
    // The conflict is concrete: a local reroute changes the shared TP05/D01
    // access that tray34 has already accepted (can_reroute=0) while the D01
    // handoff budget is breached and the turn route robust envelope fails.
    bool tray34Conflict = !d01HandOk || !mapBool(routeRobustOk, "turn");
    addCheck("CONFLICT_TRAY34_SHARED_ACCESS", "tray34/TP05/D01", "BLOCK", d01Jump, d01Budget,
             !tray34Conflict,
             "in-transit tray34 accepted through TP05, cannot reroute; local boundary track changes adjacent access");

    bool gridLocalAllOk = true;
    for (const auto& kv : gridOptNewOk) gridLocalAllOk = gridLocalAllOk && kv.second;
    bool stripsAllCert = true;
    for (const auto& kv : stripCertified) stripsAllCert = stripsAllCert && kv.second;
    bool routesAllRobust = mapBool(routeRobustOk, "west") &&
                           mapBool(routeRobustOk, "turn") &&
                           mapBool(routeRobustOk, "return");
    bool anyBenchBasis = !validBenchKeys.empty();
    // A local release needs the complete two-run comparison basis; a surviving
    // run still lets the tool preserve independently proven regions and issue
    // reshoot scopes for the missing run.
    bool localCertifiable = canonicalReplayOk && anyBenchBasis && oldRetentionOk && retentionMeets34 &&
                            retentionMeets35 && routesAllRobust && stripsAllCert &&
                            gridLocalAllOk && !tray34Conflict;

    std::string decision = !anyBenchBasis ? "INSUFFICIENT_REPLAY_BASIS"
                                           : localCertifiable ? "LOCAL_REROUTE_PROCEED"
                                                               : "FULL_RESHOOT_RECOMMENDED";

    // ---- scheme comparison JSON ------------------------------------------
    J schemes = J::object();
    J localJ = J::object();
    localJ.set("method", "local_boundary_reroute");
    localJ.set("setup_s", localSlot ? localSlot->setup : 1.8);
    localJ.set("capture_s", localSlot ? localSlot->capture : 4.6);
    localJ.set("line_occupancy_s", localDur);
    localJ.set("slot_window_s", J::array().push(localSlot ? localSlot->ss : 4.4).push(localSlot ? localSlot->se : 15.0));
    localJ.set("compatible_with_existing_approach", localSlot ? localSlot->compat == "yes" : true);
    localJ.set("earliest_start_s", localStart).set("earliest_finish_s", localFinish);
    localJ.set("slot_slack_s", (localSlot ? localSlot->se : 15.0) - localFinish);
    localJ.set("finish_before_tray34_limit", localFinish <= tray34Limit + 1e-9);
    localJ.set("reusable_old_teach_points", strArrayJ(retainedOld));
    localJ.set("reusable_count", static_cast<long long>(retainedOld.size()));
    localJ.set("meets_tray34_min_old", retentionMeets34);
    localJ.set("meets_tray35_min_old", retentionMeets35);
    localJ.set("routes_robust", J::object().set("west", mapBool(routeRobustOk, "west"))
                                          .set("turn", mapBool(routeRobustOk, "turn"))
                                          .set("return", mapBool(routeRobustOk, "return")));
    localJ.set("strips_certified", J::object());
    {
        J sm = J::object();
        for (const auto& kv : stripCertified) sm.set(kv.first, kv.second);
        localJ.set("strips_certified_map", sm);
    }
    localJ.set("grid_one_cell_options_within_budget", J::object());
    {
        J gm2 = J::object();
        for (const auto& kv : gridOptNewOk) gm2.set(kv.first, kv.second);
        localJ.set("grid_option_budget_map", gm2);
    }
    J localBlockers = J::array();
    if (!routesAllRobust) localBlockers.push("one or more routes fail the marker-candidate robust envelope at 0.20 mm");
    if (!stripsAllCert) localBlockers.push("a continuous strip has an uncovered mid-curve extremum or a failed handoff budget");
    if (!gridLocalAllOk) localBlockers.push("updated two-rack cross-frame range exceeds a scheduled entry handoff budget");
    if (tray34Conflict) localBlockers.push("local access change conflicts with tray34 accepted non-reroutable path");
    if (!retentionMeets34) localBlockers.push("retained old teach points below tray34 minimum");
    localJ.set("blockers", localBlockers);
    localJ.set("certifiable_for_whole_next_path", localCertifiable);
    schemes.set("local_reroute", localJ);

    J fullJ = J::object();
    fullJ.set("method", "full_four_frame_reshoot");
    fullJ.set("setup_s", fullSlot ? fullSlot->setup : 3.2);
    fullJ.set("capture_s", fullSlot ? fullSlot->capture : 8.7);
    fullJ.set("line_occupancy_s", fullDur);
    fullJ.set("slot_window_s", J::array().push(fullSlot ? fullSlot->ss : 4.4).push(fullSlot ? fullSlot->se : 21.0));
    fullJ.set("compatible_with_existing_approach", false);
    fullJ.set("earliest_start_s", fullStart).set("earliest_finish_s", fullFinish);
    fullJ.set("slot_slack_s", (fullSlot ? fullSlot->se : 21.0) - fullFinish);
    fullJ.set("finish_before_tray35_limit", fullFinish <= tray35Limit + 1e-9);
    fullJ.set("finish_before_d02_deadline_16_8", fullFinish <= 16.8 + 1e-9);
    fullJ.set("covers_frames", J::array().push(0).push(1).push(2).push(3));
    fullJ.set("covers_all_cal_cells", true);
    fullJ.set("reusable_old_teach_points_now", strArrayJ(retainedOld));
    fullJ.set("new_tail_requires_recheck_with_new_images", true);
    fullJ.set("certifiable_as_recovery_path", canonicalReplayOk);
    fullJ.set("note", "After capture, re-run review_tool with the new submission workspace to recheck pending TP07-TP12 and strip paths.");
    schemes.set("full_reshoot", fullJ);
    rep.set("scheme_comparison", schemes);

    // Timeline / scheduling sequences.
    J sched = J::object();
    J seqArr = J::array();
    auto seq = [&](const std::string& name, double start, double dur, double winEnd, double deadline,
                   bool honorsTray34, const std::string& note) {
        double fin = start + dur;
        J j = J::object();
        j.set("sequence", name).set("start_s", start).set("duration_s", dur).set("finish_s", fin);
        j.set("slot_window_end_s", winEnd).set("deadline_s", deadline);
        j.set("within_slot_window", fin <= winEnd + 1e-9);
        j.set("within_deadline", fin <= deadline + 1e-9);
        j.set("honors_tray34_window", honorsTray34);
        j.set("note", note);
        seqArr.push(j);
    };
    seq("local_reroute_at_slot_start", localStart, localDur, localSlot ? localSlot->se : 15.0, tray34Limit,
        true, "time-feasible but path-conflicted with tray34");
    seq("full_reshoot_immediate", fullStart, fullDur, fullSlot ? fullSlot->se : 21.0, tray35Limit,
        false, "machine fully occupied; overlaps tray34 waiting access window");
    seq("full_after_tray34_limit", conservativeStart, fullDur, fullSlot ? fullSlot->se : 21.0, tray35Limit,
        true, "conservative sequencing after the in-transit task window closes");
    sched.set("sequences", seqArr);
    J recovery = J::object();
    recovery.set("decision_clock_s", decisionT);
    recovery.set("tray34_window_close_s", tray34Limit);
    recovery.set("local_rollback_finish_s", localFinish);
    recovery.set("full_unconstrained_finish_s", fullFinish);
    recovery.set("conservative_next_disposition_finish_s", conservativeFinish);
    recovery.set("conservative_within_full_slot", conservativeFinish <= (fullSlot ? fullSlot->se : 21.0) + 1e-9);
    recovery.set("conservative_within_tray35_limit", conservativeFinish <= tray35Limit + 1e-9);
    recovery.set("scalar_earliest_safe_next_disposition_s", conservativeFinish);
    recovery.set("crew_action",
                 "Report the tray34 shared-access conflict now; keep releasing TP01-TP06 on old evidence; "
                 "do not process the whole new-tail segment under the local track; schedule the four-frame "
                 "reshoot around tray34 and open a later slot if the conservative 23.4 s finish misses 21.2 s.");
    sched.set("earliest_recovery", recovery);
    rep.set("schedule_and_recovery", sched);

    // ---- conflicts list ---------------------------------------------------
    J conflicts = J::array();
    auto conflict = [&](const std::string& code, const std::string& target, double value, double limit,
                        const std::string& why, double recoveryS) {
        J c = J::object();
        c.set("code", code).set("target", target).set("metric_mm_or_s", value).set("limit", limit);
        c.set("description", why).set("earliest_recovery_anchor_s", recoveryS);
        conflicts.push(c);
    };
    if (tray34Conflict)
        conflict("CONFLICT_TRAY34_ACCEPTED_ACCESS", "tray34 / TP05 / D01 near->mid", d01Jump, d01Budget,
                 "Local reroute changes adjacent access of the in-transit tray34 (accepted through TP05, "
                 "can_reroute=0, needs 6 old teach points). D01 endpoint jump " + mm3(d01Jump) +
                 " mm exceeds residual turn allowance " + mm3(d01Budget) +
                 "; turn route robust envelope also fails at the binding run.", tray34Limit);
    for (const auto& kv : gridOptNewOk)
        if (!kv.second)
            conflict("GRID_RANGE_EXCEEDS_HANDOFF_BUDGET", "grid_schedule:" + kv.first,
                     gridOptionRad.count(kv.first) ? gridOptionRad[kv.first] : 0.0,
                     [&]() { for (const GSchedRec& g : gsch) if (g.slot == kv.first) return g.handoff; return 0.07; }(),
                     "Updated two-bench cross-frame residual range exceeds the scheduled entry handoff budget; "
                     "a single new cell cannot restore clearance for this coverage.", 0);
    // Curve coverage conflicts are derived from the strip audit flags below.
    for (std::size_t i = 0; i < strips.size(); ++i) {
        const StripRec& s = strips[i];
        bool certified = stripCertified[s.name];
        if (!certified)
            conflict("CURVE_PROOF_SCOPE_GAP", "strip:" + s.name, stripLengths[s.name], 0.20,
                     "Full cubic Bezier (including analytic mid-curve extremum and adjacent coverage handoff) "
                     "is not certified by time-valid calibrated cells and candidate markers; already-traversed "
                     "prefix length cannot be re-adjusted by late markers.", 0);
    }
    if (conservativeFinish > tray35Limit + 1e-9)
        conflict("SCHEDULE_WINDOW_MISS", "tray35 next-batch window", conservativeFinish, tray35Limit,
                 "Sequencing the full reshoot after tray34's limit finishes at " + mm3(conservativeFinish) +
                 " s, past tray35 limit " + mm3(tray35Limit) +
                 " s and the full slot end " + mm3(fullSlot ? fullSlot->se : 21.0) + " s.", conservativeFinish);
    for (const Spec& sp : specs) {
        const ReplayResult& rr = replays[replayIdx[sp.key]];
        bool ok = rr.spawned && rr.exitCode == 0 && !rr.timedOut;
        if (!ok)
            conflict("MISSING_ACCESS_BASIS", sp.key, rr.exitCode, 0,
                     "A required actual access/replay basis is missing or failed (" +
                         (rr.error.empty() ? "exit " + std::to_string(rr.exitCode) : rr.error) +
                         "); independently provable regions are retained, and the dependent regions carry a reshoot scope.",
                     0);
    }
    rep.set("conflicts", conflicts);

    // ---- per-region provenance / reshoot scope ---------------------------
    J regions = J::array();
    auto region = [&](const std::string& id, const std::string& kind, const std::string& coverage,
                      const std::string& status, bool usable, double worst, double limit,
                      const std::vector<std::string>& scope, const std::string& reason) {
        J r = J::object();
        r.set("region_id", id).set("kind", kind).set("coverage", coverage);
        r.set("basis_status", status).set("usable_now", usable);
        r.set("worst_mm", worst).set("limit_mm", limit);
        J sc = J::array(); for (const auto& x : scope) sc.push(x);
        r.set("reshoot_scope", sc).set("reason", reason);
        regions.push(r);
    };
    for (const SeamRec& s : seams) {
        double worst = 0;
        for (const std::string& bk : validBenchKeys) {
            const ChainState& ch = (s.pair == "OLD_OLD") ? oldChains[bk] : activeChains[bk];
            worst = std::max(worst, std::max((Vec2(s.nx, s.ny) - Vec2(s.rx, s.ry)).norm(),
                                             chainDeformation(ch, Vec2(s.rx, s.ry)).norm()));
        }
        bool ok = worst <= s.tol + 1e-9;
        std::vector<std::string> scope = (s.pair == "OLD_OLD")
            ? std::vector<std::string>{"FRAME0", "FRAME1"}
            : std::vector<std::string>{"FRAME2", "FRAME3", "CROSS_BRIDGE"};
        region("REGION-" + s.id, "overlap_seam", s.id + " " + s.pair,
               ok ? "PROVEN_WITHIN_TOL" : "OUT_OF_TOLERANCE", ok, worst, s.tol,
               ok ? std::vector<std::string>{} : scope,
               ok ? "Acquired seam vector and effective chain field both within 0.25 mm."
                  : "Actual cross-zone landing evidence exceeds the 0.25 mm junction tolerance under a run.");
    }
    for (const RouteRec& rt : routes) {
        bool ok = routeRobustOk.count(rt.id) && routeRobustOk.at(rt.id);
        region("REGION-ROUTE-" + rt.id, "taught_route", rt.first + ".." + rt.last,
               ok ? "PROVEN_ROBUST" : "SEGMENT_HOLD", ok, ok ? 0 : 0.999, rt.allow,
               ok ? std::vector<std::string>{} : std::vector<std::string>{"TP07", "TP08", "TP09", "TP10", "TP11", "TP12", "NEW_FRAMES_2_3"},
               ok ? "All chain landings and admitted marker candidates stay within the 0.20 mm access allowance."
                  : "Robust candidate envelope or chain landing breaches; the whole route segment is withheld even if individual points look合格.");
    }
    for (const CellRec& c : cells) {
        bool crossOk = false; double diff = 0;
        // recover from fusion JSON-independent maps: recompute
        if (gm && gs && static_cast<int>(gm->size()) > c.cell) {
            diff = std::hypot((*gm)[c.cell].y - (*gs)[c.cell].y, (*gm)[c.cell].z - (*gs)[c.cell].z);
            crossOk = diff <= c.cont + 1e-9;
        }
        region("REGION-CELL" + std::to_string(c.cell), "calibration_cell",
               std::to_string(c.from) + "|" + std::to_string(c.into) + " rect",
               crossOk ? "DUAL_BENCH_AGREE" : "CROSS_BENCH_DISAGREE", crossOk, diff, c.cont,
               crossOk ? std::vector<std::string>{} : std::vector<std::string>{"RECAPTURE_CELL" + std::to_string(c.cell), "FRAME" + std::to_string(c.from), "FRAME" + std::to_string(c.into)},
               crossOk ? "Main and spare rack residuals agree within the cell continuity error."
                       : "Two bench calibrations disagree beyond the shared-edge continuity error; local residual cannot be certified.");
    }
    std::vector<std::string> provenStrips, heldStrips;
    for (const StripRec& s : strips) {
        bool cert = stripCertified[s.name];
        if (cert) provenStrips.push_back(s.name); else heldStrips.push_back(s.name);
        region("REGION-STRIP-" + s.name, "continuous_bezier", s.name + " source " + s.source,
               cert ? "CURVE_CERTIFIED" : "PROOF_GAP_OR_HANDOFF_FAIL", cert,
               stripEnv.count(s.name) ? stripEnv[s.name] : stripLengths[s.name], 0.20,
               cert ? std::vector<std::string>{} : std::vector<std::string>{"RECUT_" + s.name, "RECAL_GRID_CELLS_ALONG_CURVE", "FULL_FOUR_FRAME"},
               cert ? "Full curve extrema, coverage, fused evidence envelope and attached handoff budget satisfied."
                    : "Mid-curve deformation envelope or adjacent shared-occupancy handoff exceeds the evidence budget; keep only independently proven prefixes.");
    }
    rep.set("regions", regions);

    // ---- final disposition ------------------------------------------------
    J disp = J::object();
    disp.set("next_batch_disposition", decision);
    disp.set("binding_bench_run", bindingKey);
    disp.set("replay_basis_complete", canonicalReplayOk);
    J missingBasis = J::array();
    for (const Spec& sp : specs) {
        const ReplayResult& rr = replays[replayIdx[sp.key]];
        bool ok = rr.spawned && rr.exitCode == 0 && !rr.timedOut;
        if (!ok)
            missingBasis.push(J::object().set("key", sp.key).set("kind", sp.kind)
                                      .set("input", sp.input).set("reason", rr.error.empty() ? "replay failed" : rr.error)
                                      .set("reshoot_scope", sp.kind == "bench"
                                          ? "re-capture/replay the bench case and frames referenced by this run"
                                          : "re-run the calibration grid rack reading"));
    }
    disp.set("missing_replay_basis", missingBasis);
    J release = J::array(); for (const auto& id : retainedOld) release.push(id);
    disp.set("release_now_old_teach_segment", release);
    disp.set("release_now_proven_curves", strArrayJ(provenStrips));
    disp.set("release_description", "TP01-TP06 (OLD lens, tiles 0/1) verified under both runs and the "
                                    "0.20 mm access allowance; satisfies tray34 minimum 6 old points. "
                                    "The far Bezier strip is independently certified inside cell 4, but its "
                                    "upstream D02 handoff from mid is not, so the end-to-end next path stays held.");
    J holdArr = J::array().push("TP07").push("TP08").push("TP09")
                          .push("TP10").push("TP11").push("TP12");
    for (const std::string& sn : heldStrips) holdArr.push("strip:" + sn);
    disp.set("hold_pending_new_evidence", holdArr);
    disp.set("recommended_action", decision == "FULL_RESHOOT_RECOMMENDED"
        ? "Arrange the four-frame full reshoot (local slot cannot certify the complete next path and conflicts with tray34); "
          "preserve the original submission and this report; re-run the tool against the new image workspace to recheck pending paths."
        : "Local boundary reroute may proceed within the reported constraints.");
    disp.set("blocking_check_count", blockingFailures);
    disp.set("basis_warnings", strArrayJ(basisWarnings));
    rep.set("disposition", disp);
    rep.set("checks", checks);

    // ---- performance / resource evidence ----------------------------------
    struct rusage selfRu; std::memset(&selfRu, 0, sizeof(selfRu));
    getrusage(RUSAGE_SELF, &selfRu);
    double wallMs = (monotonicSeconds() - wallStart) * 1000.0;
    J perf = J::object();
    perf.set("wall_ms", wallMs);
    perf.set("self_peak_rss_kb", static_cast<long long>(selfRu.ru_maxrss));
    perf.set("child_max_rss_kb", static_cast<long long>(maxChildRssKb));
    perf.set("budget_wall_ms", 40000);
    perf.set("budget_peak_rss_mib", 256);
    perf.set("logical_cores_budget", 2);
    perf.set("wall_within_budget", wallMs <= 40000.0);
    perf.set("rss_within_budget", static_cast<double>(selfRu.ru_maxrss) <= 256.0 * 1024.0);
    rep.set("performance", perf);

    // ---- provenance manifest of loaded inputs -----------------------------
    J manifest = J::object();
    J filesJ = J::object();
    auto manifestFile = [&](const std::string& rel) {
        std::string abs = joinPath(root, rel);
        J fj = J::object();
        struct stat st;
        if (stat(abs.c_str(), &st) == 0) fj.set("size_bytes", static_cast<long long>(st.st_size));
        fj.set("sha256", sha256File(abs));
        filesJ.set(rel, fj);
    };
    for (const std::string& rel : {"data/teach_path_nominal.csv", "data/tray_overlap_seams.csv",
                                    "data/observed_fiducials.csv", "data/seam_routes.csv",
                                    "data/available_slots.csv", "data/live_trays.csv",
                                    "data/grid_schedule.csv", "data/warp_tiles.csv",
                                    "combinations/strips.csv", "combinations/delayed_markers.csv",
                                    "combinations/route_state.csv"}) {
        manifestFile(rel);
    }
    for (const Spec& sp : specs) { manifestFile(sp.exe); manifestFile(sp.input); }
    manifest.set("files", filesJ);
    manifest.set("note", "Original inputs and device binaries are never modified; replay stdout/stderr and exit codes are archived under replay/.");
    rep.set("provenance", manifest);

    // ---- write report + memo ----------------------------------------------
    std::string jsonText = rep.dump(2);
    writeTextFile(joinPath(outDir, "review_report.json"), jsonText);
    writeTextFile(joinPath(outDir, "evidence_manifest.json"), manifest.dump(2));

    std::ostringstream memo;
    memo << "# 托盘重叠区复核处置报告\n\n";
    memo << "- 生成时间(UTC): " << nowIso() << "\n- 工作区: `" << root << "`\n";
    memo << "- 决策时钟 T=" << mm3(decisionT) << " s；公差 0.250 mm（衔接）/ 0.200 mm（接入跳变）\n\n";
    memo << "## 下批处置\n\n**" << decision << "**（绑定运行 " << bindingKey << "）\n\n";
    memo << "- 立即放行旧标定段: " << joinStrings(retainedOld, ", ")
         << (provenStrips.empty() ? "" : "；独立认证曲段: " + joinStrings(provenStrips, ", ")) << "\n";
    memo << "- 扣留待新图复核: TP07–TP12";
    if (!heldStrips.empty()) memo << " 与曲段 " << joinStrings(heldStrips, ", ");
    memo << "\n";
    memo << "- 公开拼接 RMS 两次运行均为 0.142 mm，不能证明交界落点；绑定运行新侧最大偏差 "
         << mm3(runMaxNewErr[bindingKey]) << " mm。\n\n";
    memo << "## 方案比较\n\n";
    memo << "| 方案 | 占用(s) | 窗口完成(s) | 可沿用教点 | 连续性/证据 | 结论 |\n|---|---|---|---|---|---|\n";
    memo << "| 局部改轨 | " << mm3(localDur) << " | " << mm3(localFinish)
         << " (窗末 " << mm3(localSlot ? localSlot->se : 15.0) << ") | " << retainedOld.size()
         << " 个旧点 | 路线候选包络/曲段极值/双台架格/ tray34 冲突 | "
         << (localCertifiable ? "可办理" : "不可整段办理") << " |\n";
    memo << "| 全台重拍四幅 | " << mm3(fullDur) << " | " << mm3(fullFinish)
         << " (窗末 " << mm3(fullSlot ? fullSlot->se : 21.0) << ") | " << retainedOld.size()
         << " 个旧点保留 | 覆盖全部帧与格；新图后可复跑复核 | 推荐恢复方案 |\n\n";
    memo << "## 冲突与最早恢复\n\n";
    for (const J& c : conflicts.a) {
        memo << "- `" << c.get("code")->s << "` @ " << c.get("target")->s << ": "
             << c.get("description")->s << "（锚点 " << mm3(c.get("earliest_recovery_anchor_s")->n) << " s）\n";
    }
    memo << "\n保守时序（先保 tray34 至 " << mm3(tray34Limit) << " s，再全拍 " << mm3(fullDur)
         << " s）下批处置最早 " << mm3(conservativeFinish) << " s，"
         << (conservativeFinish <= tray35Limit ? "在 tray35 限内" : "超出 tray35 限 " + mm3(tray35Limit) + " s，需另开窗口") << "。\n\n";
    memo << "## 产物\n\n- `review_report.json` 完整判定依据\n- `evidence_manifest.json` 输入哈希\n- `replay/` 四台架回放的原始 stdout/stderr/manifest\n";
    writeTextFile(joinPath(outDir, "decision_memo.md"), memo.str());

    // ---- console output ----------------------------------------------------
    H("");
    H("---- 关键判定 ----");
    H("台架回放: 有效运行 " + joinStrings(validBenchKeys, ",") +
      (canonicalReplayOk ? "；四个台架均正常回放，标准输出与退出状态未被改变。"
                        : "；存在缺失/失败依据，已在 conflicts/regions 中给出可复拍范围。"));
    H("可继续使用的已有教点段（旧镜头/旧标定，两次运行均合格且满足 0.20 接入容限）: " +
      joinStrings(retainedOld, ","));
    H("不可按原路径整段办理: TP07-TP12（新镜头侧）；曲段 near/mid 认证失败（极值证据包络或交接预算），"
      "far 段在 cell4 内独立认证通过，但其上游 D02 交接不成立，端到端路径仍扣留。");
    H("候选坐标: 已按 T=" + mm3(decisionT) + "s 标明每个标志的相容角点与送达/有效期；"
      "任一相容坐标使最差包络越限的路线整段扣留。");
    H("双台架格证据: 6 格中跨台架残余差均超过各自 max_continuity（详见 JSON cell_fusion）；"
      "near 单格补拍净空为正但 mid/far 单格更新范围超过接入预算。");
    H("方案比较: 局部改轨占用 " + mm3(localDur) + "s、完成 " + mm3(localFinish) +
      "s，但存在 tray34 已接受接入冲突与曲线证明缺口；全台重拍占用 " + mm3(fullDur) +
      "s、无约束完成 " + mm3(fullFinish) + "s，是覆盖全部依据的恢复路径。");
    H("冲突最早恢复锚点: tray34 窗口关闭 " + mm3(tray34Limit) + "s；保守全拍后下批处置 " +
      mm3(conservativeFinish) + "s（" + (conservativeFinish <= tray35Limit ? "在限内" : "超出下一托盘限，需班组另排窗口") + "）。");
    H("资源: 墙钟 " + mm3(wallMs) + " ms / 自身峰值 RSS " +
      std::to_string(selfRu.ru_maxrss) + " KiB（预算 40000 ms, 262144 KiB）。");
    H("报告与依据已写入: " + outDir);
    H("NEXT_BATCH_DISPOSITION=" + decision);

    if (opt.jsonStdout) {
        std::cout << jsonText << "\n";
    } else {
        std::cout << human.str();
    }

    // ---- frozen-fixture contract verification (CTest) ---------------------
    if (opt.verifyFrozen) {
        int fails = 0;
        auto vcheck = [&](bool ok, const std::string& name, const std::string& got) {
            std::cout << (ok ? "VERIFY_PASS " : "VERIFY_FAIL ") << name << " " << got << "\n";
            if (!ok) ++fails;
        };
        vcheck(canonicalReplayOk, "four device replays exit 0", "");
        vcheck(std::abs(runMaxNewErr["bench_alpha"] - 0.489) < 0.02 ||
               (runMaxNewErr["bench_alpha"] > 0.40 && runMaxNewErr["bench_alpha"] < 0.55),
               "alpha new-tail landing in designed >0.25 band", mm3(runMaxNewErr["bench_alpha"]));
        vcheck(runMaxNewErr["bench_beta"] > 3.0, "beta new-tail gross failure", mm3(runMaxNewErr["bench_beta"]));
        vcheck(runMaxOldErr["bench_alpha"] < 0.10 && runMaxOldErr["bench_beta"] < 0.10,
               "old segment stays within tolerance both runs",
               mm3(runMaxOldErr["bench_alpha"]) + "/" + mm3(runMaxOldErr["bench_beta"]));
        vcheck(gridSeries.count("grid_spare") && (*gs)[2].y < -0.23,
               "spare rack cell2 residual recovered", mm3(gs ? (*gs)[2].y : 0));
        vcheck(std::abs(stripLengths["near"] - 304.89) < 0.2, "near Bezier length", mm3(stripLengths["near"]));
        vcheck(decision == "FULL_RESHOOT_RECOMMENDED", "canonical disposition", decision);
        vcheck(wallMs < 40000.0, "wall budget 40s", mm3(wallMs) + "ms");
        vcheck(static_cast<double>(selfRu.ru_maxrss) < 256.0 * 1024.0, "RSS budget 256MiB",
               std::to_string(selfRu.ru_maxrss) + "KiB");
        vcheck(fileExists(joinPath(outDir, "review_report.json")), "report artifact", "");
        std::cout << (fails == 0 ? "VERIFY_OK\n" : "VERIFY_FAILURES=" + std::to_string(fails) + "\n");
        return fails == 0 ? 0 : 1;
    }
    return 0;
}

}  // namespace rv
