#include "runtime.hpp"
#include <bit>
#include <cmath>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

namespace apk {
    namespace {
        struct Va {
            Addr stack, gp, fp;
            int  grOffset, fpOffset;
        };
        static_assert(sizeof(Va) == 32);
        struct Tm {
            int  sec, min, hour, day, month, year, weekday, yearday, dst, padding;
            Addr offset, zone;
        };
        static_assert(sizeof(Tm) == 56);

        template <class T>
        string printValue(const string& format, T value) {
            char buffer[2048];
            auto length = std::snprintf(buffer, sizeof(buffer), format.c_str(), value);
            if (length < 0 || size_t(length) >= sizeof(buffer))
                throw std::runtime_error("formatted value exceeds limit");
            return string(buffer, length);
        }
        // Decode bionic LP64 arguments; never forward guest pointers or unchecked
        // format strings to the Windows CRT.
        string formatArgs(Host& h, const nldyn::State& s, Addr fmt, Addr list, size_t gp = 3) {
            auto   format = h.text(fmt, 65536);
            auto   va     = list ? h.get<Va>(list) : Va{s.sp, 0, 0, 0, 0};
            size_t fp     = 0;
            auto   next   = [&](bool real = false) {
                if (!list) {
                    if (real && fp < 8) return s.v[fp++][0];
                    if (!real && gp < 8) return s.x[gp++];
                }
                int& off = real ? va.fpOffset : va.grOffset;
                if (off < 0) {
                    auto ptr  = (real ? va.fp : va.gp) + off;
                    off      += real ? 16 : 8;
                    return h.get<Addr>(ptr);
                }
                va.stack += 8;
                return h.get<Addr>(va.stack - 8);
            };
            string result;
            for (size_t i = 0; i < format.size();) {
                if (format[i] != '%') {
                    result += format[i++];
                    continue;
                }
                if (format.at(++i) == '%') {
                    result += '%';
                    ++i;
                    continue;
                }
                string spec = "%";
                while (string_view("-+#0 123456789.").find(format.at(i)) != string_view::npos) {
                    if (spec.size() > 10) throw std::runtime_error("invalid printf width");
                    spec += format[i++];
                }
                if (format.at(i) == '*' && spec.back() == '.') {
                    auto precision = uint32_t(next());
                    if (precision > 999) throw std::runtime_error("printf precision");
                    spec += std::to_string(precision);
                    ++i;
                }
                bool wide = false;
                while (format.at(i) == 'l' || format.at(i) == 'z') {
                    ++i;
                    wide = true;
                }
                char kind = format.at(i++);
                if (kind == 's') {
                    auto p   = next();
                    auto str = p ? h.text(p) : "(null)";
                    if (spec == "%") result += str;
                    else result += printValue(spec + "s", str.c_str());
                } else if (kind == 'p') result += printValue("%#llx", next());
                else if (kind == 'c') result += char(next());
                else if (kind == 'd' || kind == 'i') {
                    auto value  = next();
                    result     += printValue(spec + "lld", wide ? int64_t(value) : int64_t(int32_t(value)));
                } else if (kind == 'u' || kind == 'x' || kind == 'X') {
                    auto value  = next();
                    result     += printValue(spec + "ll" + kind, wide ? value : Addr(uint32_t(value)));
                } else if (string_view("fegEG").find(kind) != string_view::npos)
                    result += printValue(spec + kind, std::bit_cast<double>(next(true)));
                else throw std::runtime_error("unsupported guest printf specifier");
                if (result.size() > 1 << 20) throw std::runtime_error("oversized guest printf result");
            }
            return result;
        }
    } // namespace

    std::vector<Addr> Host::arguments(Addr list, size_t count) {
        auto              va = get<Va>(list);
        std::vector<Addr> out;
        while (count--) {
            if (va.grOffset < 0) {
                out.push_back(get<Addr>(va.gp + va.grOffset));
                va.grOffset += 8;
            } else {
                out.push_back(get<Addr>(va.stack));
                va.stack += 8;
            }
        }
        return out;
    }
    Addr Host::libc(const string& n) {
        auto& x = state().x;
        Addr  a = x[0], b = x[1], c = x[2], d = x[3];
        if (n == "qsort" || n == "qsort_next") {
            auto& task = thread().sort;
            if (n == "qsort") {
                if (b <= 1) return 0;
                if (task || b > 4096 || !c || c > (128ull << 20) / b) throw std::runtime_error("bad qsort");
                task = Sort{a, b, c, d, x[30]};
            } else {
                if (!task) throw std::runtime_error("invalid qsort continuation");
                auto mid = (task->lo + task->hi) / 2;
                if (int32_t(a) < 0) task->hi = mid;
                else task->lo = mid + 1;
            }
            auto& t = *task;
            if (t.lo == t.hi) {
                if (t.lo < t.index) {
                    size_t span = (t.index - t.lo + 1) * t.size;
                    Addr   pos  = t.base + t.lo * t.size;
                    Bytes  data(span);
                    read(pos, data.data(), span);
                    std::rotate(data.begin(), data.end() - t.size, data.end());
                    write(pos, data.data(), span);
                }
                if (++t.index == t.count) {
                    x[30] = t.lr;
                    task.reset();
                    return 0;
                }
                t.lo = 0;
                t.hi = t.index;
            }
            x[30]      = trap("qsort_next");
            state().pc = t.fn;
            x[1]       = t.base + (t.lo + t.hi) / 2 * t.size;
            return t.base + t.index * t.size;
        }
        if (n == "puts") return 1;
        if (n == "printf") return formatArgs(*this, state(), a, 0, 1).size();
        if ((n == "vfprintf" || n == "fprintf")
            && (a == dataSymbols.at("__sF") + 152 || a == dataSymbols.at("__sF") + 304)) {
            auto line = formatArgs(*this, state(), b, n == "vfprintf" ? c : 0, 2);
            if (line.starts_with("terminating due to uncaught exception"))
                throw std::runtime_error(line.substr(0, 160));
            return line.size();
        }
        if (n == "vsprintf") {
            auto str = formatArgs(*this, state(), b, c);
            if (!sizes.contains(a) || sizes.at(a) <= str.size()) throw std::runtime_error("vsprintf limit");
            write(a, str.c_str(), str.size() + 1);
            return str.size();
        }
        if (n == "snprintf" || n == "vsnprintf" || n == "__vsnprintf_chk" || n == "__vsprintf_chk") {
            Addr limit = b, fmt = c, args = n == "snprintf" ? 0 : d;
            if (n == "__vsnprintf_chk") {
                if (b > d) throw std::runtime_error("vsnprintf bound");
                fmt  = x[4];
                args = x[5];
            }
            if (n == "__vsprintf_chk") {
                limit = c;
                fmt   = d;
                args  = x[4];
            }
            auto out = formatArgs(*this, state(), fmt, args);
            if (limit) {
                size_t length = std::min(out.size(), limit - 1);
                write(a, out.data(), length);
                put<uint8_t>(a + length, 0);
            }
            return out.size();
        }
        if (n == "sscanf") {
            auto input = text(a), fmt = text(b);
            if (fmt == "%d.%d") {
                int  major = 0, minor = 0;
                auto parsed = sscanf_s(input.c_str(), "%d.%d", &major, &minor);
                if (parsed > 0) put(c, major);
                if (parsed > 1) put(d, minor);
                return parsed;
            }
            if (fmt == "%lf" || fmt == "%f") {
                char*  endptr;
                double real = std::strtod(input.c_str(), &endptr);
                if (endptr == input.c_str()) return 0;
                if (fmt == "%lf") put(c, real);
                else put(c, float(real));
                return 1;
            }
            if (fmt == "%ld" || fmt == "%lld" || fmt == "%d" || fmt == "%u") {
                char* endptr;
                auto  value = std::strtoll(input.c_str(), &endptr, 10);
                if (endptr == input.c_str()) return 0;
                if (fmt.size() > 2) put(c, value);
                else put(c, int(value));
                return 1;
            }
            if (fmt == "%8x-%4hx-%4hx-%2hhx%2hhx-%2hhx%2hhx%2hhx%2hhx%2hhx%2hhx") {
                unsigned parts[11]{};
                auto     count = sscanf_s(
                    input.c_str(),
                    "%8x-%4x-%4x-%2x%2x-%2x%2x%2x%2x%2x%2x",
                    parts,
                    parts + 1,
                    parts + 2,
                    parts + 3,
                    parts + 4,
                    parts + 5,
                    parts + 6,
                    parts + 7,
                    parts + 8,
                    parts + 9,
                    parts + 10
                );
                for (int i = 0; i < count; i++)
                    write(
                        i < 6 ? x[2 + i] : get<Addr>(state().sp + 8 * (i - 6)),
                        &parts[i],
                        i == 0  ? 4
                        : i < 3 ? 2
                                : 1
                    );
                return count;
            }
            throw std::runtime_error("unsupported sscanf: " + fmt.substr(0, 60));
        }
        if (n == "atoi" || n == "atol" || n == "atoll") return std::strtoll(text(a).c_str(), nullptr, 10);
        if (n == "strtoul" || n == "strtoull" || n == "strtol" || n == "strtoll") {
            if (c == 1 || c > 36) return error(22);
            auto  in = text(a);
            char* tail;
            Addr  result =
                n[4] == 'u' ? std::strtoull(in.c_str(), &tail, int(c)) : std::strtoll(in.c_str(), &tail, int(c));
            if (b) put(b, a + (tail - in.c_str()));
            return result;
        }
        if (n == "strtof" || n == "strtod" || n == "atof") {
            auto   in = text(a);
            char*  tail;
            double value    = std::strtod(in.c_str(), &tail);
            state().v[0][0] = n == "strtof" ? std::bit_cast<uint32_t>(float(value)) : std::bit_cast<Addr>(value);
            if (n != "atof" && b) put(b, a + (tail - in.c_str()));
            return 0;
        }
        // AAPCS64 keeps floating-point arguments in v0/v1 and any output pointer in x0.
        auto math = [&]<class Real>(string_view op) {
            using Bits = std::conditional_t<sizeof(Real) == 4, uint32_t, uint64_t>;
            Real p     = std::bit_cast<Real>(Bits(state().v[0][0]));
            Real q     = std::bit_cast<Real>(Bits(state().v[1][0]));
            Real y;
            if (op == "modf") {
                Real whole;
                y = std::modf(p, &whole);
                put(a, whole);
            } else if (op == "frexp") {
                int exp;
                y = std::frexp(p, &exp);
                put(a, exp);
            } else if (op == "ldexp") y = std::ldexp(p, int32_t(a));
            else if (op == "pow") y = std::pow(p, q);
            else if (op == "fmod") y = std::fmod(p, q);
            else if (op == "hypot") y = std::hypot(p, q);
            else if (op == "atan2") y = std::atan2(p, q);
            else if (op == "atan") y = std::atan(p);
            else if (op == "acos") y = std::acos(p);
            else if (op == "asin") y = std::asin(p);
            else if (op == "tan") y = std::tan(p);
            else if (op == "sin") y = std::sin(p);
            else if (op == "cos") y = std::cos(p);
            else if (op == "log") y = std::log(p);
            else if (op == "log10") y = std::log10(p);
            else if (op == "log2") y = std::log2(p);
            else if (op == "exp") y = std::exp(p);
            else if (op == "exp2") y = std::exp2(p);
            else if (op == "sqrt") y = std::sqrt(p);
            else if (op == "cbrt") y = std::cbrt(p);
            else if (op == "trunc") y = std::trunc(p);
            else if (op == "round") y = std::round(p);
            else if (op == "copysign") y = std::copysign(p, q);
            else if (op == "remainder") y = std::remainder(p, q);
            else if (op == "floor") y = std::floor(p);
            else if (op == "ceil") y = std::ceil(p);
            else return false;
            state().v[0][0] = std::bit_cast<Bits>(y);
            return true;
        };
        if (n.ends_with('f') && n != "modf") {
            if (math.operator()<float>(string_view(n).substr(0, n.size() - 1))) return 0;
        } else if (math.operator()<double>(n)) return 0;
        if (n == "wmemcpy" || n == "wmemmove") {
            if (c > 1 << 24) throw std::runtime_error("wide copy limit");
            Bytes bytes(c * 4);
            read(b, bytes.data(), bytes.size());
            write(a, bytes.data(), bytes.size());
            return a;
        }
        if (n == "wcslen") {
            for (Addr i = 0; i < 1 << 18; i++)
                if (!get<uint32_t>(a + i * 4)) return i;
            throw std::runtime_error("wide string limit");
        }
        if (n == "towlower_l") return a >= 65 && a <= 90 ? a + 32 : a;
        if (n == "gethostbyname") return 0;
        if (n == "gai_strerror") return cstring("offline");
        if (n == "strcpy" || n == "__strcpy_chk" || n == "strcat" || n == "__strcat_chk") {
            auto s   = text(b);
            auto pos = n.find("cat") != string::npos ? text(a).size() : 0;
            if (n.starts_with("__") && pos + s.size() >= c) throw std::runtime_error("string bounds");
            write(a + pos, s.c_str(), s.size() + 1);
            return a;
        }
        if (n == "strdup" || n == "strndup") {
            auto s    = text(a, n == "strdup" ? 1 << 20 : b);
            auto dest = allocate(s.size() + 1);
            write(dest, s.c_str(), s.size() + 1);
            return dest;
        }
        if (n == "strnlen") return text(a, b).size();
        if (n == "__strchr_chk") {
            auto s = text(a, c);
            if (s.size() == c) throw std::runtime_error("strchr bound");
            s.push_back(0);
            auto pos = s.find(char(b));
            return pos == string::npos ? 0 : a + pos;
        }
        if (n == "strstr" || n == "strpbrk") {
            auto s = text(a), pattern = text(b);
            auto pos = n == "strstr" ? s.find(pattern) : s.find_first_of(pattern);
            return pos == string::npos ? 0 : a + pos;
        }
        if (n == "strcasecmp" || n == "strncasecmp") {
            auto count = n == "strcasecmp" ? 1 << 20 : c;
            return _stricmp(text(a, count).c_str(), text(b, count).c_str());
        }
        if (n == "wmemchr") {
            if (c > 1 << 24) throw std::runtime_error("wmemchr limit");
            for (Addr i = 0; i < c; i++)
                if (get<uint32_t>(a + 4 * i) == uint32_t(b)) return a + 4 * i;
            return 0;
        }
        if (n == "tolower") return (a >= 'A' && a <= 'Z') ? a + 32 : a;
        if (n == "toupper") return (a >= 'a' && a <= 'z') ? a - 32 : a;
        if (n == "getenv" || n == "putenv" || n == "unsetenv") {
            auto s   = text(a);
            auto eq  = s.find('=');
            auto key = s.substr(0, eq);
            if (n == "getenv") return environment.contains(key) ? environment.at(key) + key.size() + 1 : 0;
            if (key.empty() || (n == "unsetenv" && eq != string::npos)) return error(22);
            if (eq == string::npos) environment.erase(key);
            else environment[key] = a;
            auto list = alloc(8 * (1 + environment.size()));
            put(dataSymbols.at("environ"), list);
            for (auto& [k, v] : environment) {
                put(list, v);
                list += 8;
            }
            return 0;
        }
        if (n == "isatty") {
            error((a < 3 || entropy.contains(a) || streams.contains(a)) ? 25 : 9);
            return 0;
        }
        if (n == "getcwd") {
            if (b == 1 || (a && !b)) return error(b ? 34 : 22, 0);
            if (!a) a = allocate(b ? b : 2);
            write(a, "/", 2);
            return a;
        }
        if (n == "inet_ntop" && (a == 2 || a == 10)) {
            auto addr = get<std::array<uint8_t, 16>>(b);
            char buf[64];
            if (!InetNtopA(a == 2 ? AF_INET : AF_INET6, addr.data(), buf, sizeof buf)) return error(22, 0);
            size_t len = std::strlen(buf) + 1;
            if (d < len) return error(28, 0);
            write(c, buf, len);
            return c;
        }
        if (n == "iswspace_l" || n == "iswspace" || n == "isspace") return a == 32 || (9 <= a && a <= 13);
        if (n == "iswdigit_l" || n == "isdigit") return a >= 48 && a <= 57;
        if (n == "towupper_l") return a >= 97 && a <= 122 ? a - 32 : a;
        if (n == "wctob" || n == "btowc") return a < 128 ? a : UINT64_MAX;
        if (n == "mbsrtowcs") {
            Addr   p     = get<Addr>(b);
            auto   input = text(p);
            size_t i = 0, k = 0;
            while (i < input.size() && (!a || k < c)) {
                auto     ch  = uint8_t(input[i]);
                unsigned len = ch < 128 ? 1 : ch < 224 ? 2 : ch < 240 ? 3 : 4;
                if (len > input.size() - i) return error(84);
                wchar_t units[2];
                int     count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, input.data() + i, len, units, 2);
                if (!count) return error(84);
                uint32_t cp = count == 1 ? units[0] : 0x10000 + ((units[0] - 0xd800) << 10) + (units[1] - 0xdc00);
                if (a) put(a + 4 * k, cp);
                ++k;
                i += len;
            }
            if (a) {
                if (k < c) put<uint32_t>(a + 4 * k, 0);
                put<Addr>(b, k < c ? 0 : p + i);
            }
            return k;
        }
        if (n == "strlcpy") {
            auto str = text(b);
            if (c) {
                auto amount = std::min(c - 1, str.size());
                write(a, str.data(), amount);
                put<uint8_t>(a + amount, 0);
            }
            return str.size();
        }
        if (n == "strerror" || n == "strerror_r") {
            string msg = "errno " + std::to_string(a);
            if (n == "strerror") return cstring(msg);
            if (c <= msg.size()) return 34;
            write(b, msg.c_str(), msg.size() + 1);
            return 0;
        }
        if (n == "localtime_r" || n == "gmtime_r" || n == "localtime" || n == "gmtime") {
            if (!n.ends_with("_r")) {
                if (!thread().tm) thread().tm = alloc(sizeof(Tm));
                b = thread().tm;
            }
            auto    seconds = get<time_t>(a);
            std::tm t{};
            if (gmtime_s(&t, &seconds)) return 0;
            put(b,
                Tm{t.tm_sec,
                   t.tm_min,
                   t.tm_hour,
                   t.tm_mday,
                   t.tm_mon,
                   t.tm_year,
                   t.tm_wday,
                   t.tm_yday,
                   0,
                   0,
                   0,
                   cstring("UTC")});
            return b;
        }
        if (n == "mktime" || n == "timegm") {
            auto    v = get<Tm>(a);
            std::tm tm{v.sec, v.min, v.hour, v.day, v.month, v.year, v.weekday, v.yearday, v.dst};
            auto    epochSeconds = _mkgmtime64(&tm);
            if (epochSeconds != -1)
                put(a,
                    Tm{tm.tm_sec,
                       tm.tm_min,
                       tm.tm_hour,
                       tm.tm_mday,
                       tm.tm_mon,
                       tm.tm_year,
                       tm.tm_wday,
                       tm.tm_yday,
                       0,
                       0,
                       0,
                       cstring("UTC")});
            return epochSeconds;
        }
        if (n == "strftime" || n == "strftime_l") {
            auto    v = get<Tm>(d);
            std::tm tm{v.sec, v.min, v.hour, v.day, v.month, v.year, v.weekday, v.yearday, v.dst};
            auto    fmt = text(c);
            // Reject unsupported conversions before the MSVC invalid-parameter handler.
            for (size_t i = 0; i < fmt.size(); ++i) {
                if (fmt[i] != '%') continue;
                if (fmt.at(++i) == '#') ++i;
                if (string_view("%aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYZz").find(fmt.at(i)) == string_view::npos)
                    throw std::runtime_error("strftime conversion: " + fmt);
            }
            if (!b || b > 65536) return 0;
            Bytes buf(b);
            auto  len = std::strftime(reinterpret_cast<char*>(buf.data()), b, fmt.c_str(), &tm);
            if (len) write(a, buf.data(), len + 1);
            return len;
        }
        if (n == "gettimeofday") {
            auto stamp = (gameTime.read() + epoch) / 1000;
            if (a) {
                put<Addr>(a, stamp / 1000000);
                put<Addr>(a + 8, stamp % 1000000);
            }
            if (b) put<Addr>(b, 0);
            return 0;
        }
        if (n == "prctl" && a == 15) return 0;
        if (n == "usleep" || n == "nanosleep") {
            auto delay        = n == "usleep" ? a * 1000 : get<Addr>(a) * 1000000000 + get<Addr>(a + 8);
            thread().wait     = Thread::sleeping;
            thread().deadline = gameTime.read() + delay;
            return 0;
        }
        if (n == "signal" || n == "setvbuf") return 0;
        if (n == "sched_yield") {
            yield = true;
            return 0;
        }
        if (n == "sysconf") return (a == 0x27 || a == 0x28) ? page : a == 0x60 || a == 0x61 ? 1 : UINT64_MAX;
        if (n == "socket") return error(100);
        if (n == "gethostname") {
            if (b < 10) return error(36);
            write(a, "localhost", 10);
            return 0;
        }
        if (n == "getaddrinfo") {
            put<Addr>(d, 0);
            return 2;
        }
        if (n == "setjmp" || n == "_setjmp") {
            if (jumps.size() > 256) throw std::runtime_error("jump limit");
            jumps[a] = state();
            return 0;
        }
        if (n == "longjmp" || n == "_longjmp") {
            state() = jumps.at(a);
            return b ? b : 1;
        }
        if (n == "mmap" || n == "munmap" || n == "mprotect" || n == "madvise") {
            if (!b || b > Mappings::high - Mappings::low) throw std::runtime_error("bad mapping size");
            auto size = (b + page - 1) & ~(page - 1);
            // Some loaded libraries reassert existing RW access on data pages.
            if (n == "mprotect" && c == 3 && a % page == 0 && a < Mappings::low) {
                std::vector<std::array<Addr, 3>> regions(nl_dyn_regions(cpu.get(), nullptr, 0));
                if (!regions.empty()) nl_dyn_regions(cpu.get(), regions.front().data(), regions.size());
                for (auto r : regions)
                    if (r[0] <= a && a + size <= r[1] + 1 && r[2] == c) return 0;
            }
            return mappings.apply(n, a, size, c, d, [&](Addr addr, Addr length, unsigned mode, int op) {
                check(nl_dyn_map(cpu.get(), addr, length, mode, op));
            });
        }
        return ioCall(n);
    }
} // namespace apk
