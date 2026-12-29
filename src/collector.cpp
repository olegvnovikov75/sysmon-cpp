#include "api.h"
#include "collector.h"
#include "json_mini.h"

#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include <chrono>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <climits>
#include <algorithm>
#include <sys/stat.h>
#ifdef _WIN32
// mingw без statvfs/glob — на Windows эти секции не работают (/sys отсутствует),
// нужны только для компиляции
struct statvfs { long f_bsize, f_frsize, f_blocks, f_bfree, f_bavail,
                   f_files, f_ffree, f_favail; unsigned long f_flag; long f_namemax; };
inline int statvfs(const char*, struct statvfs*) { return 0; }
struct glob_t { size_t gl_pathc; char** gl_pathv; };
#define GLOB_NOSORT 0
inline int glob(const char*, int, void*, glob_t*) { return 1; } // 1 = нет совпадений
inline void globfree(glob_t*) {}
#include <sys/types.h> // ssize_t
// mingw без readlink — /proc/PID/cwd всё равно недоступен, всегда «не найдено»
inline ssize_t readlink(const char*, char*, size_t) { return -1; }
#else
#include <sys/statvfs.h>
#include <glob.h>
#endif
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>   // v2.4b: open/read для файлов процесса (без исключений из буфера ifstream)
#include <cerrno>
#include <ctime>
#include <curl/curl.h>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#endif

// ---------- утилиты ----------

static std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string basename_of(const std::string& p) {
    size_t i = p.find_last_of('/');
    return (i == std::string::npos) ? p : p.substr(i + 1);
}

// v2.4b: безопасное чтение небольших файлов (/proc/<pid>/..., /sys/..., /proc/... ).
// Если процесс умер во время чтения, ядро отвечает ESRCH («Нет такого процесса»), и
// std::ifstream бросает исключение прямо из своего буфера (basic_filebuf::underflow).
// Без страховки это рвёт весь мониторинг: необработанное исключение = аварийный останов.
// Чтение через open/read ошибку не бросает: просто возвращает недочитанные данные.
static bool read_small_file(const std::string& path, std::string& out) {
    out.clear();
#ifdef _WIN32
    try {
        std::ifstream f(path, std::ios::binary);
        if (!f.is_open()) return false;
        out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    } catch (const std::exception&) { return false; }
#else
    int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char buf[8192];
    for (;;) {
        ssize_t n = ::read(fd, buf, sizeof(buf));
        if (n > 0) { out.append(buf, (size_t)n); if (out.size() > 4u * 1024u * 1024u) break; continue; }
        if (n < 0 && errno == EINTR) continue;
        break;                       // 0 = конец файла, ошибка = берём то, что прочитано
    }
    ::close(fd);
#endif
    return true;
}

// v2.4b: тот же подход, но сразу построчно (как читали ifstream + getline)
static bool read_lines(const std::string& path, std::vector<std::string>& lines) {
    std::string raw;
    if (!read_small_file(path, raw)) return false;
    lines.clear();
    std::string cur;
    for (char c : raw) {
        if (c == '\n') { lines.push_back(cur); cur.clear(); }
        else if (c != '\r') cur += c;
    }
    if (!cur.empty()) lines.push_back(cur);
    return true;
}

static bool read_first_line(const std::string& path, std::string& out) {
    std::vector<std::string> lines;
    if (!read_lines(path, lines) || lines.empty()) return false;
    out = lines[0];
    return true;
}

// v1.8: /metrics-источник удалён — все LLM-метрики только из лога llama-server
Collector::Collector() {}

// v2.0: основной IPv4 машины — UDP-connect трюк (пакеты НЕ отправляются),
// fallback — getaddrinfo по hostname (первой не-loopback IPv4)
std::string primary_ip(const std::string& peer) {
    std::string tgt = peer;
    size_t c = tgt.rfind(':');
    if (c != std::string::npos) tgt = tgt.substr(0, c);
    if (tgt.empty()) tgt = "8.8.8.8";
    std::string out;
    int fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        struct sockaddr_in sa;
        memset(&sa, 0, sizeof(sa));
        sa.sin_family = AF_INET;
        sa.sin_port = htons(53);
        if (inet_pton(AF_INET, tgt.c_str(), &sa.sin_addr) == 1 &&
            connect(fd, (struct sockaddr*)&sa, sizeof(sa)) == 0) {
            struct sockaddr_in me;
            memset(&me, 0, sizeof(me));
            socklen_t ml = sizeof(me);
            if (getsockname(fd, (struct sockaddr*)&me, &ml) == 0) {
                char ib[64] = "";
                if (inet_ntop(AF_INET, &me.sin_addr, ib, sizeof(ib))) out = ib;
            }
        }
#ifdef _WIN32
        closesocket(fd);
#else
        close(fd);
#endif
    }
    if (!out.empty()) return out;
    char hb[256] = "";
    gethostname(hb, sizeof(hb) - 1);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    struct addrinfo* res = nullptr;
    if (hb[0] && getaddrinfo(hb, nullptr, &hints, &res) == 0 && res) {
        for (struct addrinfo* a = res; a; a = a->ai_next) {
            if (a->ai_family == AF_INET && a->ai_addr) {
                struct sockaddr_in* sn = (struct sockaddr_in*)a->ai_addr;
                if ((ntohl(sn->sin_addr.s_addr) & 0xff000000u) != 0x7f000000u) {
                    char ib[64] = "";
                    if (inet_ntop(AF_INET, &sn->sin_addr, ib, sizeof(ib))) { out = ib; break; }
                }
            }
        }
        freeaddrinfo(res);
    }
    return out;
}

// ---------- v2.0: инкрементальный парсинг лога llama-server ----------
// Состояние живёт между циклами сбора (по одному на файл лога): читаем только
// «хвост» файла от сохранённого offset, а не перебираем окно в 500 строк каждый цикл.
// Свежесть маркеров определяет активную фазу модели (жёлтый gen/prefill в TUI).
struct LlmLogState {
    long long offset = 0;              // обработанные байты файла
    bool prochitano = false;         // v2.4: был ли уже первый прочитанный проход
    int ctx_used = 0;
    int last_task = 0;
    int last_truncated = -1;
    int live_prompt = 0;                // v1.12: подгружено prompt-токенов текущей задачи
    int live_gen = 0;                   // v1.12: n_gen текущей задачи ('n_gen = G, tg = ...')
    double spec_accept_percent = -1.0;
    double cache_reuse_percent = -1.0;
    double gen_tps = -1.0;
    double prefill2_tps = -1.0;
    std::deque<double> prefill_samples;         // последние 30 замеров 'prompt processing'
    double ts_gen = -1e18, ts_prefill = -1e18;  // время последнего вида маркеров (steady, с)
    double ts_ctx = -1e18;              // v2.2i: время последней записи ctx_used (мерж двух логов Strata)
    bool seen = false;                          // v1.11: файл уже встречался
    unsigned long long ino = 0, dev = 0;        // v1.11: идентификатор файла (смена лога)
    // v2.2: Strata MOE — куда легли эксперты (печатаются ОДИН РАЗ при старте,
    // поэтому живут в состоянии лога, а не в «свежих» метриках)
    int moe_resident = 0;                       // резидентных экспертов
    int moe_total = 0;                          // всего экспертов (0 = неизвестно)
    std::string moe_place;                      // "GPU" | "host"
    int moe_cpu_prefill = -1;                   // -1 неизвестно, 0 выключен, 1 включён
    double moe_cache_gib = -1.0;                // размер expert cache
    int moe_cache_slots = 0;                    // v2.3: СЛОТЫ кэша, реально выделенные движком
    int moe_auto_slots = 0;                     // v2.3: сколько обещал «expert cache auto»
    double moe_vram_free_mib = -1.0;            // свободный остаток VRAM
};

static void primenit_zonu(const std::string& zona);                     // v2.4: часовой пояс из файла правил
static double steady_now();                                           // v2.4: опережающее объявление
static double parse_num_at(const std::string& l, size_t pos);
static double parse_num_before(const std::string& l, size_t pos);   // (определения ниже по файлу)

// ---------- v2.4 (слово Шефа 08.12.2026 09:36): правила разбора в файле, события в кольце ----------
// Код знает только словарь полей и словарь событий. Что искать в журнале и как читать
// число — читается из sysmon-parse.json; новый движок или новая строка лога = правка файла.
static ParseSpec g_spec;
static std::string g_spec_path;
static std::deque<SysEvent> g_events;
static std::map<int, std::string> g_seen_models;   // порт → имя модели: появление и исчезновение

void sysmon_set_spec_path(const std::string& put) { g_spec_path = put; }

static void spec_reload_if_changed() {
    if (g_spec_path.empty()) return;
    static double probovalis = 0.0;
    static time_t metka_vremeni = 0;
    double now = steady_now();
    if (now - probovalis < 5.0) return;      // не чаще раза в 5 секунд
    probovalis = now;
    struct stat st;
    if (stat(g_spec_path.c_str(), &st) != 0) {
        if (g_spec.loaded) { g_spec.loaded = false; g_spec.osh = "файл правил исчез: " + g_spec_path; }
        return;
    }
    if (g_spec.loaded && st.st_mtime == metka_vremeni) return;
    metka_vremeni = st.st_mtime;
    ParseSpec novy;
    if (spec_load(g_spec_path, novy)) { g_spec = novy; primenit_zonu(novy.zona); }
    else { g_spec.loaded = false; g_spec.osh = novy.osh; }
}

// локализация времени: пояс берётся из файла правил (слово Шефа 08.12.2026 11:33) —
// машина может жить в UTC (ИКС-99), а выдача обязана быть по Москве, как в настройках ПК
static void primenit_zonu(const std::string& zona) {
    static std::string nyne;
    if (zona == nyne) return;
    nyne = zona;
    if (zona.empty()) { unsetenv("TZ"); }
    else { setenv("TZ", zona.c_str(), 1); }
    tzset();
}

static std::string vremya_msk_string() {
    time_t t = time(nullptr);
    struct tm tmv;
    localtime_r(&t, &tmv);
    char tb[32];
    strftime(tb, sizeof(tb), "%d.%m.%Y %H:%M:%S", &tmv);
    return tb;
}

void sysmon_event(const std::string& vid, int port, const std::string& model, const std::string& podrobnosti) {
    SysEvent e;
    e.at_wall = (double)time(nullptr);
    e.at = vremya_msk_string();          // время машины; ИКС-99 живёт в UTC — мерку даёт поле tz
    e.kind = vid; e.port = port; e.model = model; e.detail = podrobnosti;
    g_events.push_back(e);
    int kap = (g_spec.loaded && g_spec.event_cap > 0) ? g_spec.event_cap : 500;
    while ((int)g_events.size() > kap) g_events.pop_front();
}

const std::deque<SysEvent>& sysmon_events() { return g_events; }
const ParseSpec& sysmon_spec() { return g_spec; }

// v2.5: окно свежести маркеров активности — берётся из файла правил разбора
// (ключи «окно_гена_сек», «окно_прогрузки_сек»); если файла или ключа нет —
// значение по умолчанию, объявленное одним местом в parse_spec.h
static double okno_gen_sek() {
    return (g_spec.okno_gen_sek > 0) ? g_spec.okno_gen_sek : OKNO_GEN_SEK_DEFAULT;
}
static double okno_prefill_sek() {
    return (g_spec.okno_prefill_sek > 0) ? g_spec.okno_prefill_sek : OKNO_PREFILL_SEK_DEFAULT;
}

// поле по имени: имя → куда положить число. Неизвестное имя = false (правило ничего не ломает)
// то же для готовой записи модели (мера по api самой модели)
static bool stats_put(LLMStats& l, const std::string& pole, double zn) {
    if (pole == "ctx_used") l.ctx_used = (int)zn;
    else if (pole == "ctx_limit") l.ctx_limit = (int)zn;
    else if (pole == "gen_tps") l.gen_tps = zn;
    else if (pole == "prefill2_tps") l.prefill2_tps = zn;
    else if (pole == "cache_reuse_percent") l.cache_reuse_percent = zn;
    else if (pole == "spec_accept_percent") l.spec_accept_percent = zn;
    else if (pole == "last_task") l.last_task = (int)zn;
    else if (pole == "last_truncated") l.last_truncated = (int)zn;
    else if (pole == "moe_cache_slots") l.moe_cache_slots = (int)zn;
    else if (pole == "moe_total") l.moe_total = (int)zn;
    else return false;
    return true;
}

// значение по пути вида «live.gen_tps» из чужого json (точки — спуск по объектам)
static double json_put_ponem(const jsonmini::JVal& koren, const std::string& put) {
    const jsonmini::JVal* te = &koren;
    size_t pos = 0;
    while (true) {
        size_t tog = put.find('.', pos);
        std::string imya = put.substr(pos, (tog == std::string::npos) ? std::string::npos : tog - pos);
        te = te->find(imya.c_str());
        if (!te) return -1.0;
        if (tog == std::string::npos) break;
        pos = tog + 1;
        if (te->t != jsonmini::JVal::OBJ) return -1.0;
    }
    return (te->t == jsonmini::JVal::NUM) ? te->num : -1.0;
}

static bool spec_put(LlmLogState& s, const std::string& pole, double zn) {
    if (pole == "ctx_used") s.ctx_used = (int)zn;
    else if (pole == "last_task") s.last_task = (int)zn;
    else if (pole == "last_truncated") s.last_truncated = (int)zn;
    else if (pole == "live_prompt") s.live_prompt = (int)zn;
    else if (pole == "live_gen") s.live_gen = (int)zn;
    else if (pole == "gen_tps") s.gen_tps = zn;
    else if (pole == "prefill2_tps") s.prefill2_tps = zn;
    else if (pole == "cache_reuse_percent") s.cache_reuse_percent = zn;
    else if (pole == "spec_accept_percent") s.spec_accept_percent = zn;
    else if (pole == "moe_resident") s.moe_resident = (int)zn;
    else if (pole == "moe_total") s.moe_total = (int)zn;
    else if (pole == "moe_cpu_prefill") s.moe_cpu_prefill = (int)zn;
    else if (pole == "moe_cache_gib") s.moe_cache_gib = zn;
    else if (pole == "moe_cache_slots") s.moe_cache_slots = (int)zn;
    else if (pole == "moe_auto_slots") s.moe_auto_slots = (int)zn;
    else if (pole == "moe_vram_free_mib") s.moe_vram_free_mib = zn;
    else if (pole == "moe_place") s.moe_place = (zn > 0) ? "GPU" : "host";
    else return false;
    return true;
}

// применяет правила файла к одной строке журнала. Возвращает, сколько полей заполнено.
static int apply_spec_rules(LlmLogState& s, const std::string& l, const std::string& metka, int port, bool prigonka) {
    int sdelano = 0;
    for (const auto& r : g_spec.rules) {
        size_t p = l.find(r.anchor);
        if (p == std::string::npos) continue;
        double zn = 0.0;
        bool est_chislo = true;
        if (r.number == "нет" || r.number.empty()) {
            est_chislo = false;
        } else if (r.number == "сразу") {
            zn = parse_num_at(l, p + r.anchor.size());
        } else if (r.number.size() > 7 && r.number.compare(0, 7, "символ:") == 0) {
            size_t ot = l.find(r.number[7], p + r.anchor.size());
            zn = (ot == std::string::npos) ? 0.0 : parse_num_at(l, ot + 1);
        } else if (r.number.size() > 6 && r.number.compare(0, 6, "после:") == 0) {
            // число сразу после указанного куска строки (например «of» в «19,776 of 24,030 tokens»)
            std::string token = r.number.substr(6);
            size_t ot = l.find(token, p + r.anchor.size());
            zn = (ot == std::string::npos) ? 0.0 : parse_num_at(l, ot + token.size());
        } else if (r.number.size() > 6 && r.number.compare(0, 6, "перед:") == 0) {
            std::string token = r.number.substr(6);
            size_t ot = l.find(token, p + r.anchor.size());
            zn = (ot == std::string::npos) ? 0.0 : parse_num_before(l, ot);
        } else {
            zn = parse_num_at(l, p + r.anchor.size());
        }
        if (est_chislo) {
            zn *= r.scale;
            if (zn < r.minv || zn > r.maxv) continue;      // число не похоже на правду — правило молчит
            if (!r.target.empty() && !spec_put(s, r.target, zn)) continue;
            sdelano++;
        }
        if (!r.event.empty() && prigonka) continue;   // v2.4: при начальной прочитке всего журнала
                                                     // события не поднимаем: это история, а не событие
        if (!r.event.empty()) {
            // одно и то же событие об одной модели не пишем чаще, чем задано файлом:
            // живые строки предзаполнения идут каждая секунда, кольцо забилось бы ими
            static std::map<std::pair<int, std::string>, double> posledniy_vypusk;
            double kap_povtora = (g_spec.loaded && g_spec.povtor_sek >= 0) ? (double)g_spec.povtor_sek : 10.0;
            auto klyuch = std::make_pair(port, r.event);
            double nowm = steady_now();
            auto it = posledniy_vypusk.find(klyuch);
            if (kap_povtora > 0 && it != posledniy_vypusk.end() && (nowm - it->second) < kap_povtora) continue;
            posledniy_vypusk[klyuch] = nowm;

            std::string podrob = r.note;
            if (est_chislo) {
                char b[64];
                // читаемое число: целые без показателя, дробные — до трёх знаков
                if (zn == (double)(long long)zn && zn > -1e15 && zn < 1e15) snprintf(b, sizeof(b), "%lld", (long long)zn);
                else snprintf(b, sizeof(b), "%.3f", zn);
                if (!podrob.empty()) podrob += " · ";
                podrob += b;
            }
            sysmon_event(r.event, port, metka, podrob);
        }
    }
    return sdelano;
}

static double steady_now() {
    return std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// ---------- v2.1: Strata (X99) ----------
// Запись launch-JSON Strata: порт, engine/server-логи, имя модели.
struct StrataLaunchMeta {
    std::string log, server_log, model;
    int port = 0;
};

static bool json_str_field(const std::string& j, const std::string& key, std::string& out) {
    std::string pat = "\"" + key + "\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    size_t c = j.find(':', p + pat.size());
    if (c == std::string::npos) return false;
    size_t q1 = j.find('"', c);
    if (q1 == std::string::npos) return false;
    size_t q2 = j.find('"', q1 + 1);
    if (q2 == std::string::npos) return false;
    out = j.substr(q1 + 1, q2 - q1 - 1);
    return true;
}

static bool json_int_field(const std::string& j, const std::string& key, int& out) {
    std::string pat = "\"" + key + "\"";
    size_t p = j.find(pat);
    if (p == std::string::npos) return false;
    size_t c = j.find(':', p + pat.size());
    if (c == std::string::npos) return false;
    out = atoi(j.c_str() + c + 1);
    return out > 0;
}

// значение после "--pack" в args массива launch-JSON
static std::string json_pack_value(const std::string& jc) {
    size_t p = jc.find("\"--pack\"");
    if (p == std::string::npos) return "";
    size_t q1 = jc.find('"', p + 8);
    if (q1 == std::string::npos) return "";
    size_t q2 = jc.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return jc.substr(q1 + 1, q2 - q1 - 1);
}

// Число из строки, начиная с pos; поддержка тысяч через запятую ('24,030').
static double parse_num_at(const std::string& l, size_t pos) {
    while (pos < l.size() && !std::isdigit((unsigned char)l[pos])) pos++;
    std::string num;
    while (pos < l.size()) {
        char ch = l[pos];
        if (std::isdigit((unsigned char)ch)) { num += ch; pos++; }
        else if (ch == '.' && !num.empty() && num.find('.') == std::string::npos) { num += ch; pos++; }
        else if (ch == ',' && !num.empty() && pos + 3 < l.size() &&
                 std::isdigit((unsigned char)l[pos + 1]) && std::isdigit((unsigned char)l[pos + 2]) &&
                 std::isdigit((unsigned char)l[pos + 3])) { pos++; }   // разделитель тысяч
        else break;
    }
    return num.empty() ? -1.0 : atof(num.c_str());
}

// Число, стоящее перед позицией pos (для '93.3 tok/s' ищем по 'tok/s' назад).
static double parse_num_before(const std::string& l, size_t pos) {
    while (pos > 0 && l[pos - 1] == ' ') pos--;
    size_t end = pos;
    while (pos > 0 && (std::isdigit((unsigned char)l[pos - 1]) || l[pos - 1] == '.')) pos--;
    if (pos == end) return -1.0;
    return atof(l.substr(pos, end - pos).c_str());
}

// Маркер llama-server → обновление состояния. Форматы: классический llama.cpp и
// unsloth-форк (87G): 'draft acceptance = 0.513 (...)', 'f_sim_best = 0.967' —
// v2.0 чинит spec accept и cache reuse для 87G (раньше маркеры не совпадали).
// v1.11 (Шеф 27.10): № задачи из «живых» строк print_timing ('| task 492456 |') —
// панель видит текущую задачу сразу, а не только после её завершения
static void note_task_id(LlmLogState& s, const std::string& l) {
    size_t p = l.find("| task ");
    if (p == std::string::npos) return;
    int tv = atoi(l.c_str() + p + 7);
    if (tv > 0 && tv != s.last_task) {
        s.last_task = tv;
        s.live_prompt = 0;   // v1.12: новая задача — живые счётчики с нуля
        s.live_gen = 0;
    }
}

// v2.2: Strata MOE — куда легли эксперты и как они считаются. Строки вида:
//   'expert cache 24576 slots, 46.84 GiB of VRAM'
//   'R4 hit path ON - resident experts are computed on the GPU'
//   'token graph hit path: 24576 resident experts, decided on the device'
//   'every expert is in the GPU cache (24576 of 24576): the CPU prefill share … not armed'
//   '1300 MiB of VRAM free with everything loaded'
static void apply_moe_line(LlmLogState& s, const std::string& l) {
    size_t p, q;
    if ((p = l.find("resident experts")) != std::string::npos) {
        double n = parse_num_before(l, p);
        if (n > 0) s.moe_resident = (int)n;
        if (l.find("computed on the GPU") != std::string::npos) s.moe_place = "GPU";
        else if (l.find("on the host") != std::string::npos ||
                 l.find("host memory") != std::string::npos) s.moe_place = "host";
    }
    if ((p = l.find("expert is in the GPU cache")) != std::string::npos) {
        s.moe_place = "GPU";
        q = l.find('(', p);
        if (q != std::string::npos) {
            double a = parse_num_at(l, q + 1);
            double b = parse_num_at(l, l.find("of ", q));
            if (a > 0) s.moe_resident = (int)a;
            if (b > 0) s.moe_total = (int)b;
        }
        if (l.find("not armed") != std::string::npos) s.moe_cpu_prefill = 0;
        else if (l.find("CPU prefill share") != std::string::npos) s.moe_cpu_prefill = 1;
    }
    if (l.find("hit path ON") != std::string::npos && s.moe_place.empty()) s.moe_place = "GPU";
    if ((p = l.find("expert cache ")) != std::string::npos &&
        (q = l.find(" GiB of VRAM", p)) != std::string::npos) {
        // «expert cache 24576 slots, 46.84 GiB of VRAM» — размер берётся ПЕРЕД «GiB»,
        // а не первый номер после «cache» (там число слотов)
        double g = parse_num_before(l, q);
        if (g > 0) s.moe_cache_gib = g;
        // v2.3: там же — РЕАЛЬНО выделенные слоты кэша (не профильные 24576, а сколько влезло:
        // 256k → 24576, 160k → 24036, 8k → …). Это и есть честная цифра для панели.
        double sl = parse_num_at(l, p + 13);
        if (sl > 0) s.moe_cache_slots = (int)sl;
    }
    // v2.3: «expert cache auto: … -> 18473 slots» — оценка движка из свободного запаса,
    // НЕ то же число, что выделенные слоты. Храним отдельно, чтобы не путать.
    if ((p = l.find("expert cache auto:")) != std::string::npos) {
        size_t ar = l.rfind("->");
        if (ar != std::string::npos && ar > p) {
            double sl = parse_num_at(l, ar + 2);
            if (sl > 0) s.moe_auto_slots = (int)sl;
        }
    }
    // v2.3: «profile …: 24576 ranked pairs, built for 24576 slots» — всего экспертов в модели.
    // Раньше total брался только из строки «every expert is in the GPU cache (N of N)»,
    // которой нет, когда в кэш легли не все эксперты → панель рисовала 24036 без «/24576».
    if ((p = l.find("built for ")) != std::string::npos &&
        l.find(" slots", p) != std::string::npos && s.moe_total <= 0) {
        double t = parse_num_at(l, p + 10);
        if (t > 0) s.moe_total = (int)t;
    }
    if ((p = l.find("MiB of VRAM free")) != std::string::npos) {
        double m = parse_num_before(l, p);
        // «with everything loaded» — итоговая цифра, её держим приоритетно
        if (m > 0 && (s.moe_vram_free_mib < 0 || l.find("everything loaded") != std::string::npos))
            s.moe_vram_free_mib = m;
    }
}

// v2.2: память процесса модели — VmRSS/VmSwap из /proc/PID/status (-1 = недоступно,
// напр. процесс принадлежит другому пользователю и закрыт)
static bool read_status_vm(long pid, double& rss_gb, double& swap_gb) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/status", pid);
    // v2.4b: построчно безопасным чтением - процесс мог умереть между списком и чтением
    std::vector<std::string> lines;
    if (!read_lines(path, lines)) return false;
    bool ok = false;
    rss_gb = -1.0; swap_gb = -1.0;
    for (const std::string& line : lines) {
        if (line.rfind("VmRSS:", 0) == 0) { rss_gb = parse_num_at(line, 0) / (1024.0 * 1024.0); ok = true; }
        else if (line.rfind("VmSwap:", 0) == 0) { swap_gb = parse_num_at(line, 0) / (1024.0 * 1024.0); }
    }
    return ok;
}

// v2.2: docker-ран (agentionai, 87G): на хосте стоит КЛИЕНТ `docker run`, его RSS
// ничего не показывает. Процесс модели ищем среди процессов КОНТЕЙНЕРА:
// cgroup v2 — скоуп «docker-<id>.scope», v1 — путь «/docker/<id>». Берём того, у кого
// больше RAM: внутри контейнера модель — самый большой процесс по определению.
// (daemon'ы dockerd/containerd в эти скоупы не попадают — у них «docker.service».)
static std::string cgroup_of(long pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/cgroup", pid);
    // v2.4b: безопасное построчное чтение (файл процесса мог исчезнуть в середине чтения)
    std::vector<std::string> lines;
    if (!read_lines(path, lines)) return "";
    std::string best;
    for (const std::string& line : lines) {
        size_t c = line.find(':');
        if (c == std::string::npos) continue;
        std::string p = trim(line.substr(c + 1));
        if (p.find("docker-") != std::string::npos || p.find("/docker/") != std::string::npos) {
            best = p; break;                      // скоуп контейнера — то, что нужно
        }
        if (best.empty()) best = p;
    }
    return best;
}

static bool is_container_cgroup(const std::string& cg) {
    return cg.find("docker-") != std::string::npos || cg.find("/docker/") != std::string::npos;
}

static long member_with_max_rss(long hint_pid) {
    (void)hint_pid;                                // клиент docker run сам ВНЕ скоупа контейнера,
                                                   // поэтому ищем по всем контейнерным процессам
    DIR* proc = opendir("/proc");
    if (!proc) return -1;
    long best = -1;
    double best_rss = -1.0;
    struct dirent* e;
    while ((e = readdir(proc)) != NULL) {
        char* end;
        long pid = strtol(e->d_name, &end, 10);
        if (*end != '\0' || pid < 1) continue;
        if (!is_container_cgroup(cgroup_of(pid))) continue;
        double r = -1, s = -1;
        if (!read_status_vm(pid, r, s) || r < 0) continue;
        if (r > best_rss) { best_rss = r; best = pid; }
    }
    closedir(proc);
    return best;
}

// v2.2: готовая строка MOE для панели (из строк старта engine-лога Strata)
static std::string build_moe_line(const LlmLogState& s) {
    std::string out;
    auto add = [&](const std::string& part) { out += (out.empty() ? "" : "  \u00b7  ") + part; };
    if (s.moe_resident > 0) {
        std::string t = "experts " + std::to_string(s.moe_resident);
        if (s.moe_total > 0) t += "/" + std::to_string(s.moe_total);
        if (!s.moe_place.empty()) t += " on " + s.moe_place;
        add(t);
    }
    if (s.moe_cpu_prefill >= 0) add(std::string("CPU-prefill ") + (s.moe_cpu_prefill ? "on" : "off"));
    if (s.moe_cache_gib > 0) {
        char b[64];
        if (s.moe_cache_slots > 0)
            snprintf(b, sizeof(b), "cache %.1f Gb / %d slots", s.moe_cache_gib, s.moe_cache_slots);
        else
            snprintf(b, sizeof(b), "cache %.1f Gb", s.moe_cache_gib);
        add(b);
    }
    if (s.moe_vram_free_mib > 0) {
        char b[32]; snprintf(b, sizeof(b), "VRAM free %.1f Gb", s.moe_vram_free_mib / 1024.0);
        add(b);
    }
    return out;
}

static void apply_log_line(LlmLogState& s, const std::string& l, double now,
                             const std::string& metka, int port, bool prigonka) {
    size_t p;
    note_task_id(s, l);   // v1.11: живой № задачи
    apply_moe_line(s, l); // v2.2: MOE-разметка Strata
    // stop processing — №task, n_tokens (ctx), truncated
    p = l.find("stop processing: n_tokens = ");
    if (p != std::string::npos) {
        int v = atoi(l.c_str() + p + 28);
        if (v > 0) { s.ctx_used = v; s.ts_ctx = now; }   // §6.8c: CTX никогда не 0
        size_t t1 = l.rfind("task ", p);
        if (t1 != std::string::npos && p - t1 < 40) {
            int tv = atoi(l.c_str() + t1 + 5);
            if (tv > 0) s.last_task = tv;
        }
        size_t tr1 = l.find("truncated = ", p);
        if (tr1 != std::string::npos) s.last_truncated = atoi(l.c_str() + tr1 + 11);
        // v1.12: хвост «живой» строки (жёлтое окно после конца) = точный итог,
        // без провала в 0; следующая задача обнулит счётчики по новому №.
        if (v > 0) s.live_prompt = v;
        s.live_gen = 0;
    }
    // spec accept: 'draft acceptance [rate] = 0.51299 ( 6159 accepted / 12006 generated)'
    p = l.find("draft acceptance");
    if (p != std::string::npos) {
        size_t eq = l.find('=', p);
        if (eq != std::string::npos) {
            double v = atof(l.c_str() + eq + 1);
            if (v > 0 && v <= 1.0001) s.spec_accept_percent = v * 100.0;
            else if (v > 1.0 && v <= 100.0) s.spec_accept_percent = v;
        }
    }
    // prefill прогресс: 'prompt processing, n_tokens = N, progress = P, t = X s / Y tokens per second'
    p = l.find("prompt processing,");
    if (p != std::string::npos) {
        // v1.12 (Шеф 27.10): живой n_t — сколько токенов подгружено прямо сейчас
        size_t nt = l.find("n_tokens = ", p);
        if (nt != std::string::npos) s.live_prompt = atoi(l.c_str() + nt + 11);
        size_t toks_per_s = l.find("tokens per second", p);
        if (toks_per_s != std::string::npos) {
            size_t c1 = toks_per_s;
            while (c1 > 0 && l[c1 - 1] == ' ') c1--;
            while (c1 > 0 && l[c1 - 1] >= '0' && l[c1 - 1] <= '9') c1--;
            while (c1 > 0 && l[c1 - 1] == '.') c1--;
            while (c1 > 0 && l[c1 - 1] >= '0' && l[c1 - 1] <= '9') c1--;
            double v = atof(l.substr(c1, toks_per_s - c1).c_str());
            if (v > 0) {
                s.prefill_samples.push_back(v);
                if (s.prefill_samples.size() > 30) s.prefill_samples.pop_front();
                s.ts_prefill = now;   // prefill идёт (прогресс-строки стримятся)
            }
        }
    }
    // prompt eval time — ЧИСТАЯ скорость загрузки prompt (итог запроса;
    // НЕ маркер активности: печатается при завершении и давал бы «жёлтый» после конца)
    p = l.find("prompt eval time =");
    if (p != std::string::npos) {
        size_t ms1 = l.find("ms /", p);
        if (ms1 == std::string::npos) ms1 = l.find("ms", p);
        size_t tok1 = l.find("tokens", p);
        if (ms1 != std::string::npos && tok1 != std::string::npos) {
            size_t ms2 = ms1;
            while (ms2 > 0 && l[ms2 - 1] == ' ') ms2--;
            while (ms2 > 0 && l[ms2 - 1] >= '0' && l[ms2 - 1] <= '9') ms2--;
            while (ms2 > 0 && l[ms2 - 1] == '.') ms2--;
            while (ms2 > 0 && l[ms2 - 1] >= '0' && l[ms2 - 1] <= '9') ms2--;
            double ms_val = atof(l.substr(ms2, ms1 - ms2).c_str());
            size_t tok2 = tok1;
            while (tok2 > 0 && l[tok2 - 1] == ' ') tok2--;
            while (tok2 > 0 && l[tok2 - 1] >= '0' && l[tok2 - 1] <= '9') tok2--;
            double tok_val = atof(l.substr(tok2, tok1 - tok2).c_str());
            if (ms_val > 0 && tok_val > 0) s.prefill2_tps = tok_val / (ms_val / 1000.0);
        }
    }
    // decode gen — 'tg = X t/s' (при декоде стримится примерно каждые 3 секунды)
    p = l.find("tg = ");
    if (p != std::string::npos) {
        // v1.12: живые сгенерированные токены той же задачи ('n_gen = G, tg = ...')
        size_t ng = l.find("n_gen = ");
        if (ng != std::string::npos) s.live_gen = atoi(l.c_str() + ng + 8);
        size_t c1 = p + 5;
        while (c1 < l.size() && l[c1] == ' ') c1++;
        size_t c2 = c1;
        while (c2 < l.size() && l[c2] >= '0' && l[c2] <= '9') c2++;
        if (c2 < l.size() && l[c2] == '.') {
            c2++;
            while (c2 < l.size() && l[c2] >= '0' && l[c2] <= '9') c2++;
        }
        if (c2 > c1) {
            s.gen_tps = atof(l.substr(c1, c2 - c1).c_str());
            s.ts_gen = now;
        }
    }
    // ---------- v2.1: маркеры Strata (engine-лог, итог запроса) ----------
    // 'strata serve: prompt N tokens = R reused + U read in MS ms (P tok/s),
    //   G generated in GS ms (X tok/s), drafts accepted A of B, C checkpoints'
    p = l.find(" tokens = ");
    if (p != std::string::npos) {
        size_t pp = (p > 7) ? l.rfind("prompt ", p) : std::string::npos;
        size_t ru = l.find(" reused + ", p);
        size_t ri = (ru == std::string::npos) ? std::string::npos : l.find(" read in ", ru);
        if (pp != std::string::npos && ri != std::string::npos) {
            double n      = parse_num_at(l, pp + 7);
            double reused = parse_num_at(l, p + 10);
            size_t par1   = l.find('(', ri);
            double ptok   = (par1 == std::string::npos) ? -1.0 : parse_num_at(l, par1);
            size_t gi     = (par1 == std::string::npos) ? std::string::npos : l.find(" generated in ", par1);
            double gn     = parse_num_at(l, gi);
            size_t par2   = (gi == std::string::npos) ? std::string::npos : l.find('(', gi);
            double gtok   = (par2 == std::string::npos) ? -1.0 : parse_num_at(l, par2);
            if (n > 0) {
                s.ctx_used = (int)n;  s.ts_ctx = now;
                if (reused >= 0) s.cache_reuse_percent = 100.0 * reused / n;
                s.last_task++;                     // у Strata нет №task — считаем завершённые запросы
                s.live_prompt = (int)n;
                s.live_gen = (gn > 0) ? (int)gn : 0;
                // v2.5: итоговая строка — момент конца запроса: прогрузка только что шла,
                // генерация шла, если есть «G generated». Это метки свежести для active
                // (окно из файла правил): панель честно показывает недавнюю фазу,
                // а после прорехи — idle, а не пустую строку.
                s.ts_prefill = now;
                if (gn > 0) s.ts_gen = now;
            }
            if (ptok > 0) {
                s.prefill_samples.push_back(ptok);
                if (s.prefill_samples.size() > 30) s.prefill_samples.pop_front();
            }
            if (gtok > 0) s.gen_tps = gtok;
            size_t da = l.find("drafts accepted ");
            if (da != std::string::npos) {
                double a = parse_num_at(l, da + 16);
                size_t ofp = l.find(" of ", da + 16);
                double b = (ofp == std::string::npos) ? -1.0 : parse_num_at(l, ofp + 4);
                if (a > 0 && b > 0) s.spec_accept_percent = 100.0 * a / b;
            }
        }
    }
    // ---------- v2.1: маркеры Strata (server-лог, живые) ----------
    // 'reading the prompt: 19,776 of 24,030 tokens, 4 s so far' — живой префилл
    p = l.find("reading the prompt: ");
    if (p != std::string::npos) {
        double cur = parse_num_at(l, p + 20);
        size_t ofp = l.find(" of ", p);
        double tot = (ofp == std::string::npos) ? -1.0 : parse_num_at(l, ofp + 4);
        if (cur > 0) s.live_prompt = (int)cur;
        // v2.2i (Шеф 02.11): «of Y» — размер prompt ТЕКУЩЕГО запроса; присваиваем, а не
        // максимизируем: новый (меньший) запрос должен уменьшать ctx, а не упираться в исторический пик.
        if (tot > 0) { s.ctx_used = (int)tot; s.ts_ctx = now; }   // ctx живой, ещё до итоговой строки движка
        s.ts_prefill = now;
    }
    // 'thinking: 90 of budget 24576 (max 32768) tokens, 94.7 tok/s, 11 s'
    // 'writing a tool call: exec: 1101 of max 32768 tokens, 90.6 tok/s, 20 s'
    // v2.5: 'answering: 7951 of max 65536 tokens, 16.3 tok/s, 501 s' — главный живой
    // маркер генерации Strata (обычный ответ без раздумий стримится только им);
    // без него панель теряла «gen» на длинном ответе, хотя ядро было занято
    p = l.find("thinking: ");
    if (p == std::string::npos) p = l.find("writing a tool call: ");
    if (p == std::string::npos) p = l.find("answering: ");
    if (p != std::string::npos) {
        double g = parse_num_at(l, p);
        size_t tsp = l.find("tok/s", p);
        double sp = (tsp == std::string::npos) ? -1.0 : parse_num_before(l, tsp);
        if (g > 0) s.live_gen = (int)g;
        if (sp > 0) s.gen_tps = sp;
        s.ts_gen = now;
    }
    // 'done: 1259 tokens in 21 s (93.3 tok/s)' — итог генерации (не маркер активности)
    p = l.find("done: ");
    if (p != std::string::npos) {
        size_t ti = l.find(" tokens in ", p);
        if (ti != std::string::npos) {
            size_t tsp = l.find("tok/s", ti);
            if (tsp != std::string::npos) {
                double v = parse_num_before(l, tsp);
                if (v > 0) s.gen_tps = v;
            }
        }
    }
    // cache reuse: 'sim_best = X' / unsloth-форк: 'f_sim_best = X' (0..1)
    p = l.find("sim_best = ");
    if (p != std::string::npos) {
        size_t c1 = p + 11;
        while (c1 < l.size() && l[c1] == ' ') c1++;
        size_t c2 = c1;
        while (c2 < l.size() && l[c2] >= '0' && l[c2] <= '9') c2++;
        if (c2 < l.size() && l[c2] == '.') {
            c2++;
            while (c2 < l.size() && l[c2] >= '0' && l[c2] <= '9') c2++;
        }
        if (c2 > c1) {
            double v = atof(l.substr(c1, c2 - c1).c_str());
            if (v >= 0 && v <= 1.0001) s.cache_reuse_percent = 100.0 * v;
        }
    }
    // v2.4: сначала отработали зашитые якоря, теперь файл правил — он главный,
    // если описывает ту же строку (переопределяет поле и даёт событие)
    if (g_spec.loaded) apply_spec_rules(s, l, metka, port, prigonka);
}

// дочитать файл лога от сохранённого offset до конца (ротация — перечитать с начала)
static void update_llm_log(LlmLogState& s, const std::string& path,
                            const std::string& metka, int port) {
    if (path.empty()) return;
    struct stat st0;
    if (stat(path.c_str(), &st0) != 0) return;
    long long sz = (long long)st0.st_size;
    // v1.11 (Шеф 27.10, закрывает баг 23.10): лог заменён или усечён — сервер
    // перезапустился. Обнуляем состояние: никаких «вчерашних цифр» мёртвого
    // сервера; до первой задачи новой жизни — task прочерк, n_t/trnc нули.
    if (s.seen && (st0.st_ino != s.ino || st0.st_dev != s.dev || sz < s.offset))
        s = LlmLogState();
    s.seen = true; s.ino = (unsigned long long)st0.st_ino; s.dev = (unsigned long long)st0.st_dev;
    if (s.offset > sz) s.offset = 0;
    FILE* f = fopen(path.c_str(), "r");
    if (!f) return;
#ifdef _WIN32
    if (_fseeki64(f, s.offset, SEEK_SET) != 0) { fclose(f); return; }
#else
    if (fseeko(f, (off_t)s.offset, SEEK_SET) != 0) { fclose(f); return; }
#endif
    double now = steady_now();
    bool prigonka = !s.prochitano;      // v2.4: первый заход — читаем историю, события с неё не пишем
    s.prochitano = true;
    char buf[8192];
    long long pos = s.offset;
    while (fgets(buf, sizeof(buf), f)) {
        size_t n = strlen(buf);
        apply_log_line(s, buf, now, metka, port, prigonka);
        pos += (long long)n;
    }
    s.offset = pos;
    fclose(f);
}


void Collector::collect() {
    // Разделы собираются по одному и каждый закрывается своим try: файл в /proc
    // может исчезнуть прямо во время чтения (ошибка filebuf underflow, ESRCH),
    // и прежде это обрывало надзор аварийно. Теперь раздел просто пропускается,
    // а число пропусков видно в поле sboev_chteniya.
    auto sdelat = [this](void (Collector::*funkciya)()) {
        try { (this->*funkciya)(); }
        catch (const std::exception&) { ++sboev_chteniya; }
        catch (...) { ++sboev_chteniya; }
    };
    sdelat(&Collector::collect_cpu);
    sdelat(&Collector::collect_ram);
    sdelat(&Collector::collect_gpu);
    sdelat(&Collector::collect_sensors);
    sdelat(&Collector::collect_disks);
    sdelat(&Collector::collect_net);
    sdelat(&Collector::collect_llm);

    // метаданные снимка
    char hb[256] = "";
    gethostname(hb, sizeof(hb) - 1);
    host = hb[0] ? hb : "localhost";
    ip = primary_ip("");   // v2.0
    try { std::ifstream f("/proc/uptime"); f >> uptime_s; }
    catch (const std::exception&) { ++sboev_chteniya; }
    time_t t = time(nullptr);
    char tb[32];
    strftime(tb, sizeof(tb), "%d.%m.%Y %H:%M:%S", localtime(&t));
    ts = tb;
}

// v2.0: суб-рефреш TUI (каждые ~0.5 с): только дешёвые быстрые источники,
// реалтайв загрузки ядер и LLM-метрик; GPU/диски/сеть — на полном цикле
void Collector::collect_fast() {
    auto sdelat = [this](void (Collector::*funkciya)()) {
        try { (this->*funkciya)(); }
        catch (const std::exception&) { ++sboev_chteniya; }
        catch (...) { ++sboev_chteniya; }
    };
    sdelat(&Collector::collect_cpu);
    sdelat(&Collector::collect_net);
    sdelat(&Collector::collect_llm);
}

// ---------- CPU ----------

void Collector::collect_cpu() {
    struct CpuLine { uint64_t idle, total; };
    auto read_all = [](std::vector<CpuLine>& per_core, CpuLine& whole) -> bool {
        std::ifstream stat("/proc/stat");
        if (!stat.is_open()) return false;
        std::string line;
        per_core.clear();
        whole = {0, 0};
        while (std::getline(stat, line)) {
            if (line.compare(0, 3, "cpu") != 0) break;   // cpu-строки идут в начале /proc/stat
            std::istringstream ls(line);
            std::string name;
            uint64_t user, nice, system, idle_, iowait, irq, softirq, steal = 0;
            if (!(ls >> name >> user >> nice >> system >> idle_ >> iowait >> irq >> softirq >> steal)) continue;
            CpuLine c;
            c.idle = idle_ + iowait + steal;
            c.total = user + nice + system + idle_ + iowait + irq + softirq + steal;
            if (name == "cpu") whole = c;
            else per_core.push_back(c);
        }
        return whole.total > 0 || !per_core.empty();
    };

    std::vector<CpuLine> per_core;
    CpuLine whole = {0, 0};
    if (!read_all(per_core, whole)) return;
    if (first_cpu_) {
        prev_cpu_idle_ = whole.idle;
        prev_cpu_total_ = whole.total;
        prev_core_.clear();
        for (const auto& c : per_core) prev_core_.push_back({c.idle, c.total});
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        if (!read_all(per_core, whole)) return;
        first_cpu_ = false;
    }

    uint64_t idle_delta = whole.idle - prev_cpu_idle_;
    uint64_t total_delta = whole.total - prev_cpu_total_;
    cpu.usage = (total_delta > 0) ? 100.0 * (1.0 - (double)idle_delta / total_delta) : 0.0;
    prev_cpu_idle_ = whole.idle;
    prev_cpu_total_ = whole.total;

    // v2.0: загрузка каждого ядра (для вертикальных индикаторов)
    cpu.core_usage.clear();
    if (prev_core_.size() != per_core.size()) {
        prev_core_.assign(per_core.size(), {0, 0});
        cpu.core_usage.assign(per_core.size(), 0.0);   // первый проход — нули
    } else {
        for (size_t i = 0; i < per_core.size(); i++) {
            uint64_t id = per_core[i].idle - prev_core_[i].first;
            uint64_t tt = per_core[i].total - prev_core_[i].second;
            double u = (tt > 0) ? 100.0 * (1.0 - (double)id / tt) : 0.0;
            if (u < 0) u = 0;
            if (u > 100) u = 100;
            cpu.core_usage.push_back(u);
        }
    }
    for (size_t i = 0; i < per_core.size(); i++) prev_core_[i] = {per_core[i].idle, per_core[i].total};

    cpu.temperature = cpu_temperature();

    std::ifstream loadavg("/proc/loadavg");
    if (loadavg.is_open()) loadavg >> cpu.load1 >> cpu.load5 >> cpu.load15;

    cpu.cores = std::thread::hardware_concurrency();
    if (cpu.cores == 0) cpu.cores = 1;

    // модель CPU (из /proc/cpuinfo, читаем один раз)
    if (cpu.model.empty()) {
        std::ifstream ci("/proc/cpuinfo");
        std::string l;
        while (std::getline(ci, l)) {
            if (l.find("model name") != std::string::npos) {
                size_t p = l.find(':');
                if (p != std::string::npos) cpu.model = trim(l.substr(p + 1));
                break;
            }
        }
        if (cpu.model.size() > 60) cpu.model = cpu.model.substr(0, 60) + "…";
    }
}

double Collector::cpu_temperature() {
    static const char* wanted[] = {"x86_pkg_temp", "cpu_thermal", "soc_thermal", "coretemp", nullptr};
    char path[512];
    for (int z = 0; ; z++) {
        snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/type", z);
        std::string type;
        if (!read_first_line(path, type)) break;
        type = trim(type);
        for (int i = 0; wanted[i]; i++) {
            if (type == wanted[i]) {
                snprintf(path, sizeof(path), "/sys/class/thermal/thermal_zone%d/temp", z);
                int t = 0;
                std::ifstream f(path);
                if (f >> t && t >= 1000) return t / 1000.0;
                return -1.0;
            }
        }
    }
    // hwmon: k10temp / coretemp / x86_pkg_temp (без fork'а sensors каждую секунду)
    {
        static const char* hw_wanted[] = {"k10temp", "coretemp", "x86_pkg_temp", nullptr};
        DIR* hw = opendir("/sys/class/hwmon");
        if (hw) {
            struct dirent* e;
            while ((e = readdir(hw)) != NULL) {
                if (strncmp(e->d_name, "hwmon", 5) != 0) continue;
                snprintf(path, sizeof(path), "/sys/class/hwmon/%s/name", e->d_name);
                std::string nm;
                { std::ifstream nf(path); std::getline(nf, nm); }
                for (int i = 0; hw_wanted[i]; i++) {
                    if (nm == hw_wanted[i]) {
                        snprintf(path, sizeof(path), "/sys/class/hwmon/%s/temp1_input", e->d_name);
                        int t = 0;
                        std::ifstream tf(path);
                        if (tf >> t && t >= 1000) { closedir(hw); return t / 1000.0; }
                        break;
                    }
                }
            }
            closedir(hw);
        }
    }
    // fallback: sensors (Tctl / Package id 0)
    FILE* f = popen("sensors 2>/dev/null | grep -E 'Tctl|Package id 0:' | head -1", "r");
    if (f) {
        char buf[256];
        std::string line;
        while (fgets(buf, sizeof(buf), f)) line += buf;
        pclose(f);
        size_t p = line.find_first_of("0123456789");
        if (p != std::string::npos) {
            int v = atoi(line.c_str() + p);
            return v > 0 ? (double)v : -1.0;
        }
    }
    return -1.0;
}

// ---------- RAM ----------

void Collector::collect_ram() {
    std::ifstream meminfo("/proc/meminfo");
    if (!meminfo.is_open()) return;

    uint64_t mem_total = 0, mem_available = 0, swap_total = 0, swap_free = 0;

    std::string line;
    while (std::getline(meminfo, line)) {
        std::istringstream ls(line);
        std::string key;
        uint64_t value;
        if (!(ls >> key >> value)) continue;
        if (key == "MemTotal:") mem_total = value;
        else if (key == "MemAvailable:") mem_available = value;
        else if (key == "SwapTotal:") swap_total = value;
        else if (key == "SwapFree:") swap_free = value;
    }

    ram.total_gb = mem_total / (1024.0 * 1024.0);
    ram.used_gb = (mem_total - mem_available) / (1024.0 * 1024.0);
    ram.usage_percent = mem_total > 0 ? 100.0 * ram.used_gb / ram.total_gb : 0.0;
    ram.swap_total_gb = swap_total / (1024.0 * 1024.0);
    ram.swap_used_gb = (swap_total - swap_free) / (1024.0 * 1024.0);
}

// ---------- GPU ----------

static std::string amd_gpu_name(const std::string& card) {
    // PCI-адрес: readlink /sys/class/drm/cardN/device
    char buf[512];
    snprintf(buf, sizeof(buf), "/sys/class/drm/%s/device", card.c_str());
    std::string pci;
    FILE* f = popen(("readlink -f " + std::string(buf) + " 2>/dev/null").c_str(), "r");
    if (f) {
        char b2[512];
        if (fgets(b2, sizeof(b2), f)) pci = trim(b2);
        pclose(f);
    }
    pci = basename_of(pci);  // 0000:00:02.0

    if (pci.empty()) return "AMD GPU";
    std::string cmd = "lspci -s " + pci + " 2>/dev/null";
    f = popen(cmd.c_str(), "r");
    if (!f) return "AMD GPU";
    char line[512];
    std::string out;
    while (fgets(line, sizeof(line), f)) out += line;
    pclose(f);
    out = trim(out);
    if (out.empty()) return "AMD GPU";
    // формат: "c6:00.0 Display controller: Vendor [VendorID] Device (rev c1)"
    // имя устройства — после "[VendorID] "
    std::string dev;
    size_t b = out.find('[');
    if (b != std::string::npos) {
        size_t e = out.find(']', b);
        if (e != std::string::npos && e + 1 < out.size()) dev = trim(out.substr(e + 1));
    }
    if (dev.empty()) {
        size_t p = out.rfind(": ");
        if (p != std::string::npos) dev = trim(out.substr(p + 2));
    }
    // убираем (rev XX)
    size_t r = dev.rfind(" (rev ");
    if (r != std::string::npos) dev = dev.substr(0, r);
    // "Device 1586" — нет имени в pci.ids
    if (dev.rfind("Device ", 0) == 0) dev = "AMD GPU";
    if (dev.size() > 28) dev = dev.substr(0, 28);
    return dev.empty() ? "AMD GPU" : dev;
}

// v2.2: как карта подключена к шине (статика при старте — не живой мониторинг).
// Читаем sysfs (без root работает): current_link_speed/width + max_*.
// Формат: "PCIe1 x16" — ширина и поколение; если ширина меньше максимальной —
// добавляем "(max x8)": видно, что карта в слоте сидит кривее, чем умеет.
static std::string pcie_link_desc(const std::string& dev_dir) {
    auto rd = [&](const char* f) -> std::string {
        std::ifstream in(dev_dir + "/" + f);
        std::string v; std::getline(in, v);
        return trim(v);
    };
    std::string spd = rd("current_link_speed");       // "8.0 GT/s PCIe"
    std::string wid = rd("current_link_width");       // "16"
    if (wid.empty()) return "";
    std::string maxw = rd("max_link_width");
    std::string maxs = rd("max_link_speed");
    // поколения PCIe по скорости линии (GT/s на линию: 1→2.5, 2→5, 3→8, 4→16, 5→32, 6→64)
    auto gen_of = [](const std::string& s) -> std::string {
        if (s.find("2.5") == 0) return "1";
        if (s.find("5.0") == 0) return "2";
        if (s.find("8.0") == 0) return "3";
        if (s.find("16.0") == 0) return "4";
        if (s.find("32.0") == 0) return "5";
        if (s.find("64.0") == 0) return "6";
        return "";
    };
    // справка — ВОЗМОЖНОСТИ слота: на X99 у CMP 170HX в простое линия уезжает в 2.5 GT/s,
    // поэтому поколение берём из max_link_speed (если есть), а не из текущего
    std::string gen = gen_of(!maxs.empty() ? maxs : spd);
    std::string cgen = gen_of(spd);
    std::string out = "PCIe" + (gen.empty() ? "?" : gen) + " x" + wid;
    if (!maxw.empty() && maxw != wid) out += " (max x" + maxw + ")";
    if (!cgen.empty() && !gen.empty() && cgen != gen)
        out += " \u00b7 now g" + cgen;                  // простой/энергосбережение: линия тише
    return out;
}

// v2.2: адрес шины у NVIDIA (nvidia-smi пишет домен 8-значным: 00000000:04:00.0,
// в sysfs он 4-значный: 0000:04:00.0)
static std::string pci_dev_dir_from_busid(const std::string& busid) {
    size_t c1 = busid.find(':');
    if (c1 == std::string::npos) return "";
    std::string dom = busid.substr(0, c1);
    while (dom.size() > 4 && dom[0] == '0') dom = dom.substr(1);
    if (dom.empty()) dom = "0000";
    std::string dir = "/sys/bus/pci/devices/" + dom + busid.substr(c1);   // ":04:00.0"
    struct stat st;
    if (stat(dir.c_str(), &st) != 0) return "";
    return dir;
}

void Collector::collect_gpu() {
    gpus.clear();

    // NVIDIA
    std::string nvcmd = "nvidia-smi --query-gpu=index,name,utilization.gpu,memory.used,memory.total,temperature.gpu,clocks.sm,power.draw --format=csv,noheader,nounits";
#ifndef _WIN32
    nvcmd += " 2>/dev/null";
#endif
    FILE* n = popen(nvcmd.c_str(), "r");
    if (n) {
        char buf[512];
        while (fgets(buf, sizeof(buf), n)) {
            GPUStats gpu;
            gpu.vendor = "nvidia";
            int idx = -1, util = -1, temp = -1, clk = -1;
            char name[256] = "";
            unsigned long mu = 0, mt = 0;
            double pow = -1;
            int got = sscanf(buf, "%d, %255[^,], %d, %lu, %lu, %d, %d, %lf",
                             &idx, name, &util, &mu, &mt, &temp, &clk, &pow);
            if (got >= 6) {
                gpu.index = idx;
                gpu.name = trim(name);
                gpu.utilization = util >= 0 ? (double)util : -1.0;
                // nvidia-smi (nounits) отдаёт VRAM в MiB
                gpu.vram_used_gb = mu / 1024.0;
                gpu.vram_total_gb = mt / 1024.0;
                gpu.temperature = temp >= 0 ? (double)temp : -1.0;
                gpu.clock_mhz = clk >= 0 ? (double)clk : -1.0;
                if (pow > 0) gpu.power_watts = pow; // [N/A] -> -1 (не показываем)
                gpus.push_back(gpu);
            }
        }
        pclose(n);
    }

    // AMD (sysfs): маркер — mem_info_vram_total
    if (gpus.empty()) {
        DIR* drm = opendir("/sys/class/drm");
        if (drm) {
            struct dirent* entry;
            while ((entry = readdir(drm)) != NULL) {
                if (strncmp(entry->d_name, "card", 4) != 0) continue;
                char path[512];
                snprintf(path, sizeof(path), "/sys/class/drm/%s/device/mem_info_vram_total", entry->d_name);
                FILE* f = fopen(path, "r");
                if (!f) continue;
                fclose(f);

                GPUStats gpu;
                gpu.vendor = "amd";
                gpu.index = atoi(entry->d_name + 4);
                gpu.name = amd_gpu_name(entry->d_name);

                unsigned long v = 0;
                snprintf(path, sizeof(path), "/sys/class/drm/%s/device/gpu_busy_percent", entry->d_name);
                f = fopen(path, "r");
                if (f) { if (fscanf(f, "%lu", &v) == 1) gpu.utilization = (double)v; fclose(f); }

                snprintf(path, sizeof(path), "/sys/class/drm/%s/device/mem_info_vram_used", entry->d_name);
                f = fopen(path, "r");
                if (f) { if (fscanf(f, "%lu", &v) == 1) gpu.vram_used_gb = v / (1024.0 * 1024.0 * 1024.0); fclose(f); }

                snprintf(path, sizeof(path), "/sys/class/drm/%s/device/mem_info_vram_total", entry->d_name);
                f = fopen(path, "r");
                if (f) { if (fscanf(f, "%lu", &v) == 1) gpu.vram_total_gb = v / (1024.0 * 1024.0 * 1024.0); fclose(f); }

                // температура + мощность: hwmon (glob)
                snprintf(path, sizeof(path), "/sys/class/drm/%s/device/hwmon/hwmon*/temp1_input", entry->d_name);
                glob_t gb;
                if (glob(path, GLOB_NOSORT, NULL, &gb) == 0 && gb.gl_pathc > 0) {
                    f = fopen(gb.gl_pathv[0], "r");
                    if (f) { long t = 0; if (fscanf(f, "%ld", &t) == 1 && t > 0) gpu.temperature = t / 1000.0; fclose(f); }
                    globfree(&gb);
                }
                snprintf(path, sizeof(path), "/sys/class/drm/%s/device/hwmon/hwmon*/power1_input", entry->d_name);
                glob_t gp;
                if (glob(path, GLOB_NOSORT, NULL, &gp) == 0 && gp.gl_pathc > 0) {
                    f = fopen(gp.gl_pathv[0], "r");
                    if (f) { long p = 0; if (fscanf(f, "%ld", &p) == 1 && p > 0) gpu.power_watts = p / 1000000.0; fclose(f); }
                    globfree(&gp);
                }

                gpus.push_back(gpu);
            }
            closedir(drm);
        }
    }

    // v2.2: PCIe-статика — «как карта воткнута» (ширина/поколение). Считается ОДИН РАЗ
    // на индекс: это не живая метрика, а справка при старте (Шеф 02.11)
    for (auto& g : gpus) {
        static std::map<int, std::string> cache;
        auto it = cache.find(g.index);
        if (it == cache.end()) {
            std::string dir;
            if (g.vendor == "nvidia") {
                std::string q = "nvidia-smi --query-gpu=index,pci.bus_id --format=csv,noheader";
#ifndef _WIN32
                q += " 2>/dev/null";
#endif
                FILE* b = popen(q.c_str(), "r");
                if (b) {
                    char line[256];
                    while (fgets(line, sizeof(line), b)) {
                        int idx = -1; char bus[128] = "";
                        if (sscanf(line, "%d, %127[^\n]", &idx, bus) == 2 && idx == g.index)
                            dir = pci_dev_dir_from_busid(trim(bus));
                    }
                    pclose(b);
                }
            } else {
                char path[256];
                snprintf(path, sizeof(path), "/sys/class/drm/card%d/device", g.index);
                struct stat st;
                if (stat(path, &st) == 0) dir = path;
            }
            it = cache.emplace(g.index, dir.empty() ? std::string() : pcie_link_desc(dir)).first;
        }
        g.pcie = it->second;
    }
}

// ---------- Датчики (hwmon, кроме CPU и GPU — они уже в своих секциях) ----------

void Collector::collect_sensors() {
    sensors.clear();
    DIR* hw = opendir("/sys/class/hwmon");
    if (!hw) return;
    struct dirent* entry;
    while ((entry = readdir(hw)) != NULL) {
        if (strncmp(entry->d_name, "hwmon", 5) != 0) continue;
        char path[512];
        snprintf(path, sizeof(path), "/sys/class/hwmon/%s/name", entry->d_name);
        std::ifstream nf(path);
        std::string chip;
        std::getline(nf, chip);
        // CPU (k10temp/coretemp) и GPU (amdgpu) показаны в своих секциях;
        // acpitz/ACAD — ACPI-зона и адаптер, часто врут или пусты
        if (chip == "k10temp" || chip == "coretemp" || chip == "cpu_thermal" ||
            chip == "acpitz" || chip == "ACAD" || chip == "amdgpu") continue;
        for (int n = 1; n <= 8; n++) {
            snprintf(path, sizeof(path), "/sys/class/hwmon/%s/temp%d_input", entry->d_name, n);
            std::ifstream tf(path);
            long millic = 0;
            if (!(tf >> millic) || millic < 1000 || millic > 150000) continue; // отсев мёртвых датчиков
            std::string label = "temp" + std::to_string(n);
            snprintf(path, sizeof(path), "/sys/class/hwmon/%s/temp%d_label", entry->d_name, n);
            std::ifstream lf(path);
            std::string l;
            if (std::getline(lf, l) && !l.empty()) label = l;
            SensorStats s;
            s.name = chip + " " + label;
            s.temp = millic / 1000.0;
            sensors.push_back(s);
        }
    }
    closedir(hw);
}

// ---------- Диски (целые, без партиций) ----------

// mountpoint из /proc/mounts: unescape \NNN (\040 = пробел и т.п.)
static std::string unescape_mp(const std::string& s) {
    std::string r;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 3 < s.size()) {
            char a = s[i+1], b = s[i+2], c = s[i+3];
            if (a >= '0' && a <= '7' && b >= '0' && b <= '7' && c >= '0' && c <= '7') {
                r += (char)((a-'0')*64 + (b-'0')*8 + (c-'0'));
                i += 3; continue;
            }
        }
        r += s[i];
    }
    return r;
}

// pv (sda1 / nvme0n1p2) → целый диск (sda / nvme0n1)
static std::string pv_to_disk(const std::string& pv) {
    size_t i = pv.size();
    while (i > 0 && isdigit((unsigned char)pv[i-1])) i--;
    if (i > 0 && pv[i-1] == 'p' && pv.rfind("nvme", 0) == 0) i--; // nvme0n1p2 → nvme0n1
    return pv.substr(0, i);
}

// Тип ФС на партиции (blkid; результат кэшируем — ФС за время работы не меняется).
// blkid не всегда в PATH — пробуем известные пути.
static std::string part_fs_type(const std::string& part) {
    static std::map<std::string, std::string> cache;
    auto it = cache.find(part);
    if (it != cache.end()) return it->second;
    std::string type;
    const char* bins[] = {"/sbin/blkid", "/usr/sbin/blkid", "blkid"};
    for (int i = 0; i < 3 && type.empty(); i++) {
        std::string cmd = std::string(bins[i]) + " -s TYPE -o value /dev/" + part + " 2>/dev/null";
        FILE* f = popen(cmd.c_str(), "r");
        if (!f) continue;
        char b[128] = "";
        if (fgets(b, sizeof(b), f)) type = trim(b);
        int rc = pclose(f);
        if (getenv("SYSMON_DEBUG"))
            fprintf(stderr, "[blkid] %s -> '%s' rc=%d\n", part.c_str(), type.c_str(), rc);
    }
    cache[part] = type;
    return type;
}

// Занятость ФС на диске: прямые партиции + LVM (dm → slaves → pv).
// Дополнительно: суммарный размер партиций с распознаваемой ФС (part_fs_gb)
// и их типы (fs_names) — для дисков без смонтированной ФС.
static void disk_usage(const std::string& disk, double& used_gb, double& total_gb,
                       double& part_fs_gb, std::string& fs_names) {
    used_gb = 0; total_gb = 0; part_fs_gb = 0; fs_names.clear();
    // /proc/mounts (свежий, псевдо-ФС отсечены)
    std::vector<std::pair<std::string, std::string>> mounts;  // (dev, mountpoint)
    { std::ifstream m("/proc/mounts"); std::string line;
      while (std::getline(m, line)) {
          std::istringstream ls(line); std::string dev, mp, fst;
          if (!(ls >> dev >> mp >> fst)) continue;
          if (fst == "tmpfs" || fst == "devtmpfs" || fst == "proc" || fst == "procfs" ||
              fst == "sysfs" || fst == "cgroup" || fst == "cgroup2" || fst == "overlay" ||
              fst == "squashfs" || fst == "iso9660" || fst == "efivarfs" || fst == "mqueue" ||
              fst == "debugfs" || fst == "tracefs" || fst == "securityfs" || fst == "pstore" ||
              fst == "bpf" || fst == "configfs" || fst == "ramfs" || fst == "autofs" ||
              fst == "hugetlbfs" || fst == "binfmt_misc" ||
              fst.rfind("fuse", 0) == 0 || fst.rfind("nsfs", 0) == 0) continue;
          mounts.push_back({dev, unescape_mp(mp)});
      } }
    // партиции диска
    std::vector<std::string> parts;
    { DIR* d = opendir(("/sys/block/" + disk).c_str());
      if (d) { struct dirent* e;
        while ((e = readdir(d)) != NULL) {
            std::string p = e->d_name;
            if (p[0] == '.') continue;
            char path[256];
            snprintf(path, sizeof(path), "/sys/block/%s/%s/partition", disk.c_str(), p.c_str());
            struct stat st; if (stat(path, &st) == 0) parts.push_back(p);
        } closedir(d); } }
    // ФС на партициях (blkid): даже не смонтированная ФС занимает место на диске
    for (const auto& p : parts) {
        std::string fs = part_fs_type(p);
        if (fs.empty()) continue;
        unsigned long long sectors = 0;
        char path[256];
        snprintf(path, sizeof(path), "/sys/block/%s/%s/size", disk.c_str(), p.c_str());
        { std::ifstream f(path); f >> sectors; }
        part_fs_gb += sectors * 512.0 / (1024.0 * 1024.0 * 1024.0);
        if (fs_names.find(fs) == std::string::npos)
            fs_names += (fs_names.empty() ? "" : ",") + fs;
    }
    // LVM-томы, чьи PV на этом диске
    std::vector<std::string> my_vols;
    { DIR* db = opendir("/sys/block");
      if (db) { struct dirent* e;
        while ((e = readdir(db)) != NULL) {
            std::string dm = e->d_name;
            if (dm.rfind("dm-", 0) != 0) continue;
            char path[256]; std::string vol;
            snprintf(path, sizeof(path), "/sys/block/%s/dm/name", dm.c_str());
            { std::ifstream f(path); std::getline(f, vol); vol = trim(vol); }
            if (vol.empty()) continue;
            char spath[256]; snprintf(spath, sizeof(spath), "/sys/block/%s/slaves", dm.c_str());
            DIR* ds = opendir(spath); if (!ds) continue;
            struct dirent* se; bool mine = false;
            while ((se = readdir(ds)) != NULL) {
                std::string pv = se->d_name;
                if (pv[0] == '.') continue;
                if (pv_to_disk(pv) == disk) { mine = true; break; }
            }
            closedir(ds);
            if (mine) my_vols.push_back(vol);
        } closedir(db); } }
    // суммируем ФС
    struct statvfs sv;
    for (const auto& mt : mounts) {
        const std::string& dev = mt.first;
        if (dev.rfind("/dev/", 0) != 0) continue;
        bool hit = false;
        std::string b = dev.substr(5);
        for (const auto& p : parts) if (b == p) { hit = true; break; }
        if (!hit && dev.rfind("/dev/mapper/", 0) == 0) {
            std::string vol = dev.substr(12);
            for (const auto& v : my_vols) if (v == vol) { hit = true; break; }
        }
        if (hit && statvfs(mt.second.c_str(), &sv) == 0) {
            total_gb += (double)sv.f_blocks * sv.f_frsize / (1024.0*1024.0*1024.0);
            used_gb  += (double)(sv.f_blocks - sv.f_bavail) * sv.f_frsize / (1024.0*1024.0*1024.0);
        }
    }
}

// v2.2: трафик и занятость диска — /proc/diskstats (счётчики с старта, берём дельты).
// Поля после имени: reads merged rsect ms_r writes merged wsect ms_w discards merged
// sdisc ms_d flush inflight io_ms weighted…; io_ms = время, пока диск был занят.
static bool diskstats_lookup(const std::string& name,
                             uint64_t& rsec, uint64_t& wsec, uint64_t& io_ms, bool& have_busy) {
    std::ifstream f("/proc/diskstats");
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream ls(line);
        std::string maj, min, dev;                 // ФОРМАТ: «maj min NAME …» — имя ТРЕТИЙ токен
        if (!(ls >> maj >> min >> dev) || dev != name) continue;
        uint64_t v[18] = {0};
        int n = 0;
        while (n < 18 && (ls >> v[n])) n++;
        if (n < 8) return false;
        rsec = v[2];                               // sectors read
        wsec = v[6];                               // sectors written
        have_busy = (n >= 16);                     // v[15] = «ms doing I/O» (накопительно)
        io_ms = have_busy ? v[15] : 0;
        return true;
    }
    return false;
}

void Collector::collect_disks() {
    disks.clear();
    DIR* d = opendir("/sys/block");
    if (!d) return;
    struct dirent* e;
    while ((e = readdir(d)) != NULL) {
        std::string name = e->d_name;
        // skip "."/".." и виртуальные/оптические
        if (name[0] == '.' ||
            name.rfind("loop", 0) == 0 || name.rfind("ram", 0) == 0 ||
            name.rfind("dm-", 0) == 0 || name.rfind("sr", 0) == 0 ||
            name.rfind("zram", 0) == 0 || name.rfind("md", 0) == 0) continue;
        // партиция имеет symlink "partition" → показываем только целые диски
        char path[512];
        snprintf(path, sizeof(path), "/sys/block/%s/partition", name.c_str());
        struct stat st;
        if (stat(path, &st) == 0) continue;

        DiskStats dk;
        dk.name = name;

        // размер (секторы по 512 байт); size=0 — мёртвый слот кардридера (SD/MMC и т.п.)
        unsigned long long sectors = 0;
        snprintf(path, sizeof(path), "/sys/block/%s/size", name.c_str());
        { std::ifstream f(path); f >> sectors; }
        if (sectors == 0) continue;
        dk.size_gb = sectors * 512.0 / (1024.0 * 1024.0 * 1024.0);

        // тип: NVMe по имени, иначе rotational (1=HDD, 0=SSD)
        if (name.rfind("nvme", 0) == 0) {
            dk.type = "NVMe";
        } else {
            int rot = -1;
            snprintf(path, sizeof(path), "/sys/block/%s/queue/rotational", name.c_str());
            { std::ifstream f(path); f >> rot; }
            dk.type = (rot == 1) ? "HDD" : "SSD";
        }

        // модель: SCSI/SAS — device/model; NVMe — /sys/class/nvme/nvmeX/model
        std::string model;
        snprintf(path, sizeof(path), "/sys/block/%s/device/model", name.c_str());
        { std::ifstream f(path); std::getline(f, model); model = trim(model); }
        if (model.empty() && name.rfind("nvme", 0) == 0) {
            size_t i = 4; // после "nvme"
            while (i < name.size() && isdigit((unsigned char)name[i])) i++;
            std::string ctrl = name.substr(0, i);  // nvme0n1 -> nvme0
            snprintf(path, sizeof(path), "/sys/class/nvme/%s/model", ctrl.c_str());
            std::ifstream f(path); std::getline(f, model); model = trim(model);
        }
        if (model.size() > 40) model = model.substr(0, 40) + "…";
        dk.model = model;

        // занятость ФС на диске (прямые партиции + LVM)
        double ug = 0, tg = 0, pfg = 0;        std::string fsn;
        disk_usage(name, ug, tg, pfg, fsn);
        if (tg > 0) {
            dk.used_gb = ug; dk.total_gb = tg; dk.usage_percent = 100.0 * ug / tg;
        } else if (pfg > 0) {
            // смонтированной ФС нет — считаем по партициям:
            // сколько места занято партициями с распознаваемой ФС
            dk.by_partitions = true;
            dk.fs = fsn;
            dk.used_gb = pfg;
            dk.total_gb = dk.size_gb;
            dk.usage_percent = dk.size_gb > 0 ? 100.0 * pfg / dk.size_gb : 0.0;
        }

        // v2.2: пропускная способность и занятость (дельты между кадрами)
        {
            uint64_t rs = 0, ws = 0, io = 0;
            bool have_busy = false;
            if (diskstats_lookup(name, rs, ws, io, have_busy)) {
                double now = steady_now();
                auto it = prev_disk_.find(name);
                if (it != prev_disk_.end() && have_busy && std::get<4>(it->second) >= 0) {
                    double dt = now - std::get<3>(it->second);
                    if (dt > 0.05) {
                        uint64_t prs = std::get<0>(it->second), pws = std::get<1>(it->second);
                        uint64_t pio = std::get<2>(it->second);
                        dk.read_mbs  = (rs >= prs ? rs - prs : 0) * 512.0 / (1024.0 * 1024.0) / dt;
                        dk.write_mbs = (ws >= pws ? ws - pws : 0) * 512.0 / (1024.0 * 1024.0) / dt;
                        if (io >= pio)
                            dk.busy_percent = 100.0 * (double)(io - pio) / (dt * 1000.0);
                        if (dk.busy_percent > 100.0) dk.busy_percent = 100.0;
                        // v2.2c: на некоторых ядрах (blk-mq/NVMe, 6.8 на X99) счётчик
                        // «ms doing I/O» не двигается даже при 700 MB/s. Врать «0%» нельзя —
                        // помечаем как неизвестно («—»), MB/s при этом честные.
                        if (io == pio && (dk.read_mbs > 0.05 || dk.write_mbs > 0.05))
                            dk.busy_percent = -1.0;
                    }
                }
                prev_disk_[name] = {rs, ws, io, now, have_busy ? 1.0 : -1.0};
            }
        }

        disks.push_back(dk);
    }
    closedir(d);
    std::sort(disks.begin(), disks.end(),
              [](const DiskStats& a, const DiskStats& b) { return a.name < b.name; });
}

// ---------- Сеть ----------

void Collector::collect_net() {
    net.ifaces.clear();
    net.rx_mbps = 0.0;
    net.tx_mbps = 0.0;

    double now = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (prev_net_ts_ == 0.0) prev_net_ts_ = now;
    double dt = now - prev_net_ts_;
    if (dt <= 0.01) dt = 0.01;
    prev_net_ts_ = now;

    DIR* d = opendir("/sys/class/net");
    if (!d) return;
    struct dirent* entry;
    while ((entry = readdir(d)) != NULL) {
        std::string name = entry->d_name;
        if (name == "lo") continue;
        if (name.rfind("veth", 0) == 0 || name.rfind("br-", 0) == 0 ||
            name.rfind("docker", 0) == 0 || name.rfind("tailscale", 0) == 0) continue;

        char path[512];
        std::string state;
        snprintf(path, sizeof(path), "/sys/class/net/%s/operstate", name.c_str());
        if (!read_first_line(path, state) || trim(state) != "up") continue;

        uint64_t rx = 0, tx = 0;
        snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/rx_bytes", name.c_str());
        std::ifstream frx(path); frx >> rx;
        snprintf(path, sizeof(path), "/sys/class/net/%s/statistics/tx_bytes", name.c_str());
        std::ifstream ftx(path); ftx >> tx;

        auto it = prev_net_.find(name);
        NetStats::Iface ifc;
        ifc.name = name;
        if (it != prev_net_.end()) {
            uint64_t drx = rx >= it->second.first ? rx - it->second.first : 0;
            uint64_t dtx = tx >= it->second.second ? tx - it->second.second : 0;
            ifc.rx_mbps = drx / (1024.0 * 1024.0) / dt;
            ifc.tx_mbps = dtx / (1024.0 * 1024.0) / dt;
        }
        // первый проход — дельты ещё нет, показываем 0
        net.ifaces.push_back(ifc);
        net.rx_mbps += ifc.rx_mbps;
        net.tx_mbps += ifc.tx_mbps;
        prev_net_[name] = {rx, tx};
    }
    closedir(d);
}

// ---------- LLM (llama-server) ----------

// ---------- v2.3: живая привязка Strata (порт — из слушающего сокета) ----------
// Дескрипторы ~/.local/state/strata/launch/*.json переживают мини-тесты: запуск
// мини-профиля на том же пакете оставлял свой JSON, и плитка показывала мёртвый порт
// и мёртвые цифры при живом процессе. Источник истины теперь — САМ ПРОЦЕСС:
//   · порт — из LISTEN-сокета процесса или его родителя (у Strata слушает python-обвязка
//     serve.server, движок — её ребёнок);
//   · engine-лог — из fd 1/2 самого движка (они открыты на launch/<тег>.engine.log);
//   · launch-JSON — только справочник (имя модели, server-лог), ищется по тегу лога.
static void listen_inode_ports(std::map<std::string, int>& out) {   // fd-ключ → порт
    const char* files[] = {"/proc/net/tcp", "/proc/net/tcp6"};
    for (int fi = 0; fi < 2; fi++) {
        std::ifstream f(files[fi]);
        if (!f.is_open()) continue;
        std::string line;
        bool hdr = true;
        while (std::getline(f, line)) {
            if (hdr) { hdr = false; continue; }
            std::istringstream ss(line);
            std::string sl, la, ra, st, tx, tr, tmo, uid, rew, ino, rest;
            if (!(ss >> sl >> la >> ra >> st >> tx >> tr >> tmo >> uid >> rew >> ino)) continue;
            if (st != "0A") continue;                       // 0A = LISTEN
            size_t col = la.find(':');
            if (col == std::string::npos) continue;
            int p = (int)strtol(la.c_str() + col + 1, NULL, 16);
            if (p > 0) out["socket:[" + ino + "]"] = p;
        }
    }
}

static long ppid_of(long pid) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%ld/status", pid);
    // v2.4b: безопасное чтение: умерший процесс давал ESRCH и необработанное исключение
    std::vector<std::string> lines;
    if (!read_lines(path, lines)) return 0;
    for (const std::string& line : lines)
        if (line.rfind("PPid:", 0) == 0) return atol(line.c_str() + 5);
    return 0;
}

// engine-лог этого процесса (fd 1/2) — точнее нельзя: это то, куда движок ПИШЕТ сейчас
static std::string fd_engine_log(long pid) {
    for (int fd = 1; fd <= 2; fd++) {
        char lp[80];
        snprintf(lp, sizeof(lp), "/proc/%ld/fd/%d", pid, fd);
        char tb[1024];
        ssize_t n = readlink(lp, tb, sizeof(tb) - 1);
        if (n <= 0) continue;
        tb[n] = '\0';
        std::string t(tb);
        // v2.5:engine-лог живёт не только в /launch/ (serve.server с --config пишет куда
        // скажут); если имя кончается на .engine.log — это он, откуда бы ни лежал
        if (t.size() > 11 && t.compare(t.size() - 11, 11, ".engine.log") == 0) return t;
    }
    return "";
}

// v2.5: serve.server со старым control не пишет launch-JSON; дескриптор запуска —
// его --config. Ищем --config у предков процесса движка (до 6 уровней).
static std::string arg_value(const std::vector<std::string>& args, const std::vector<std::string>& names);
static std::string ancestor_config_path(long pid) {
    long cur = pid;
    for (int hop = 0; hop < 6 && cur > 1; hop++) {
        cur = ppid_of(cur);
        std::string raw;
        char path[64];
        snprintf(path, sizeof(path), "/proc/%ld/cmdline", cur);
        if (!read_small_file(path, raw) || raw.find("--config") == std::string::npos) continue;
        std::vector<std::string> args;
        std::string cur_ar;
        for (char c : raw) {
            if (c == '\0') { if (!cur_ar.empty()) { args.push_back(cur_ar); cur_ar.clear(); } }
            else cur_ar += c;
        }
        if (!cur_ar.empty()) args.push_back(cur_ar);
        std::string cfg = arg_value(args, {"--config"});
        if (cfg.empty()) continue;
        if (cfg[0] != '/') {
            char dir[64], tb[512];
            snprintf(dir, sizeof(dir), "/proc/%ld/cwd", cur);
            ssize_t n = readlink(dir, tb, sizeof(tb) - 1);
            if (n > 0) { tb[n] = '\0'; cfg = std::string(tb) + "/" + cfg; }
        }
        return cfg;
    }
    return "";
}

// порт LISTEN-сокета, который держит процесс или один из его предков
static int listen_port_of_tree(long pid) {
    static std::map<std::string, int> ports;   // кэш карты сокетов на 5 с
    static double pts = -1e18;
    double nowm = steady_now();
    if (nowm - pts > 5.0) { pts = nowm; ports.clear(); listen_inode_ports(ports); }
    if (ports.empty()) return 0;
    long cur = pid;
    for (int hop = 0; hop < 6 && cur > 1; hop++) {
        char dir[64];
        snprintf(dir, sizeof(dir), "/proc/%ld/fd", cur);
        DIR* d = opendir(dir);
        if (d) {
            struct dirent* e;
            while ((e = readdir(d)) != NULL) {
                if (e->d_name[0] == '.') continue;
                char lp[320];
                snprintf(lp, sizeof(lp), "%s/%s", dir, e->d_name);
                char tb[256];
                ssize_t n = readlink(lp, tb, sizeof(tb) - 1);
                if (n <= 0) continue;
                tb[n] = '\0';
                auto it = ports.find(std::string(tb));
                if (it != ports.end()) { closedir(d); return it->second; }
            }
            closedir(d);
        }
        cur = ppid_of(cur);
    }
    return 0;
}

// server-лог Strata из пути engine-лога (launch/<тег>.engine.log → runtime/launch-<тег>.server.log)
static std::string strata_server_log_for(const std::string& engine_log) {
    if (engine_log.empty()) return "";
    size_t sl = engine_log.find("/launch/");
    if (sl == std::string::npos) return "";
    std::string base = basename_of(engine_log);
    size_t dot = base.find(".engine.log");
    if (dot == std::string::npos) return "";
    return engine_log.substr(0, sl) + "/runtime/launch-" + base.substr(0, dot) + ".server.log";
}

// тег запуска из имени engine-лога: «iq3_s-160k.engine.log» → «iq3_s-160k»
static std::string strata_tag_of_log(const std::string& engine_log) {
    if (engine_log.empty()) return "";
    std::string base = basename_of(engine_log);
    size_t dot = base.find(".engine.log");
    return (dot == std::string::npos) ? "" : base.substr(0, dot);
}

static std::string arg_value(const std::vector<std::string>& args, const std::vector<std::string>& names) {
    for (size_t i = 0; i < args.size(); i++) {
        const std::string& a = args[i];
        for (const auto& n : names) {
            if (a == n) {
                if (i + 1 < args.size()) return args[i + 1];
            } else if (a.rfind(n + "=", 0) == 0) {
                return a.substr(n.size() + 1);
            }
        }
    }
    return "";
}

void Collector::collect_llm() {
    llms.clear();
    spec_reload_if_changed();   // v2.4: файл правил можно править на ходу

    DIR* proc = opendir("/proc");
    if (!proc) return;
    struct dirent* entry;
    while ((entry = readdir(proc)) != NULL) {
#ifndef _WIN32
        if (entry->d_type != DT_DIR) continue;   // mingw: d_type не заполняется
#endif
        char* end;
        long pid = strtol(entry->d_name, &end, 10);
        if (*end != '\0' || pid < 1) continue;

        char path[256];
        snprintf(path, sizeof(path), "/proc/%ld/cmdline", pid);
        // v2.4b: сплошное чтение через open/read: процесс мог умереть между readdir и чтением,
        // ifstream в таком случае бросал исключение из буфера и рвал весь обход
        std::string raw;
        if (!read_small_file(path, raw)) continue;

        // разбить на аргументы
        std::vector<std::string> args;
        std::string cur;
        for (char c : raw) {
            if (c == '\0') { if (!cur.empty()) { args.push_back(cur); cur.clear(); } }
            else cur += c;
        }
        if (!cur.empty()) args.push_back(cur);

        // v1.10: docker-раны (agentionai, 87G): на хосте процесс = `docker run ...` —
        // строки "llama-server" в cmdline нет (аргументы разделены нулями!),
        // но аргументы -m/--alias/-c и путь .gguf на месте
        bool is_docker_llm = false;
        bool is_strata = false;   // v2.1: движок Strata (X99)
        if (raw.find("llama-server") == std::string::npos) {
            bool docker_run = (args.size() >= 2 && basename_of(args[0]) == "docker" && args[1] == "run");
            bool looks_llm = (raw.find("--alias") != std::string::npos || raw.find(".gguf") != std::string::npos);
            if (docker_run && looks_llm) is_docker_llm = true;
            else if (args.size() >= 2 &&
                     (basename_of(args[0]) == "strata" ||
                      basename_of(args[0]).rfind("strata-", 0) == 0) &&   // v2.3+: движки strata-inkling и т.п.
                     raw.find("--serve") != std::string::npos &&
                     (raw.find("--pack") != std::string::npos ||
                      raw.find("--native") != std::string::npos))         // инклинг: --serve --native …strata
                is_strata = true;   // 'strata --serve --pack … --native …gguf' — порт НЕ в cmdline
            else continue;
        }

        std::string port_s = arg_value(args, {"--port"});
        int port = atoi(port_s.c_str());
        if (port <= 0 && is_docker_llm) {
            // v1.10: у контейнерного llama-server нет --port (внутри 8080),
            // реальный порт — хостовая часть -p HOST:CONTAINER
            for (size_t i = 0; i + 1 < args.size(); i++) {
                if (args[i] == "-p" || args[i] == "--publish") {
                    const std::string& pv = args[i + 1];
                    size_t colon = pv.find(':');
                    port = atoi((colon == std::string::npos) ? pv.c_str() : pv.substr(0, colon).c_str());
                    if (port > 0) break;
                }
            }
        }
        // v2.1: Strata (X99) — порт и логи берутся из launch-JSON (~/.local/state/strata)
        std::string strata_engine_log, strata_server_log, strata_model;
        if (is_strata) {
            // справочник дескрипторов: по тегу запуска и по имени пакета (кэш 30 с)
            static std::map<std::string, StrataLaunchMeta> by_pack, by_tag;
            static double meta_ts = -1e18;
            double nowm = steady_now();
            if (nowm - meta_ts > 30.0) {
                meta_ts = nowm;
                by_pack.clear();
                by_tag.clear();
                const char* home = getenv("HOME");
                if (home) {
                    glob_t gl;
                    std::string pat = std::string(home) + "/.local/state/strata/launch/*.json";
                    if (glob(pat.c_str(), GLOB_NOSORT, nullptr, &gl) == 0) {
                        for (size_t gi = 0; gi < gl.gl_pathc; gi++) {
                            std::ifstream jf(gl.gl_pathv[gi]);
                            if (!jf.is_open()) continue;
                            std::string jc((std::istreambuf_iterator<char>(jf)),
                                            std::istreambuf_iterator<char>());
                            StrataLaunchMeta m;
                            if (!json_int_field(jc, "port", m.port)) continue;
                            json_str_field(jc, "log", m.log);
                            json_str_field(jc, "model_name", m.model);
                            if (m.log.empty()) continue;
                            m.server_log = strata_server_log_for(m.log);
                            std::string packv = json_pack_value(jc);
                            if (!packv.empty()) by_pack[basename_of(packv)] = m;
                            std::string tag = strata_tag_of_log(m.log);        // v2.3
                            if (!tag.empty()) by_tag[tag] = m;
                        }
                        globfree(&gl);
                    }
                }
            }
            // v2.3: привязка к ЖИВОМУ процессу: лог — из его fd, порт — из LISTEN-сокета
            std::string live_log = fd_engine_log(pid);
            int live_port = listen_port_of_tree(pid);
            std::string tag = strata_tag_of_log(live_log);
            const StrataLaunchMeta* meta = nullptr;
            if (!tag.empty()) {
                auto jt = by_tag.find(tag);
                if (jt != by_tag.end()) meta = &jt->second;
            }
            if (!meta) {                       // дескриптор этого тега не найден — прежний путь
                std::string packv = arg_value(args, {"--pack"});
                if (!packv.empty()) packv = basename_of(packv);
                auto it = by_pack.find(packv);
                if (it != by_pack.end()) meta = &it->second;
            }
            if (!meta) {
                // v2.5: запуск serve.server через --config (старый control) не пишет
                // launch-JSON; читаем справочные поля из самого конфига запуска
                static std::map<std::string, StrataLaunchMeta> by_cfg;
                static double cfg_ts = -1e18;
                if (nowm - cfg_ts > 30.0) { cfg_ts = nowm; by_cfg.clear(); }
                std::string cfg = ancestor_config_path(pid);
                if (!cfg.empty()) {
                    auto it = by_cfg.find(cfg);
                    if (it == by_cfg.end()) {
                        StrataLaunchMeta m;
                        std::ifstream jf(cfg);
                        if (jf.is_open()) {
                            std::string jc((std::istreambuf_iterator<char>(jf)),
                                            std::istreambuf_iterator<char>());
                            json_int_field(jc, "port", m.port);
                            json_str_field(jc, "log", m.log);
                            json_str_field(jc, "model_name", m.model);
                        }
                        it = by_cfg.emplace(cfg, m).first;
                    }
                    if (it->second.port > 0 || !it->second.log.empty()) meta = &it->second;
                }
            }
            // порт: живой сокет главнее дескриптора (дескриптор может быть от мини-теста)
            if (live_port > 0) port = live_port;
            else if (meta) port = meta->port;
            if (port <= 0) continue;           // ни сокета, ни дескриптора — плитки не будет
            strata_engine_log = !live_log.empty() ? live_log
                              : (meta ? meta->log : std::string());
            strata_server_log = strata_server_log_for(strata_engine_log);
            if (meta) strata_model = meta->model;
        }

        if (port <= 0) continue;

        std::string model = arg_value(args, {"--alias"});
        if (model.empty()) {
            model = arg_value(args, {"-m", "--model"});
            if (!model.empty()) model = basename_of(model);
        }
        if (model.empty()) model = strata_model;   // v2.1: model_name из launch-JSON

        std::string ctx_s = arg_value(args, {"-c", "--ctx-size", "--max-context"});
        int ctx_limit = atoi(ctx_s.c_str());

        LLMStats llm;
        llm.port = port;
        llm.engine = is_strata ? "strata" : "llama";   // v2.2: заголовок панели
        llm.model_name = model.empty() ? "(\u0431\u0435\u0437 \u0438\u043c\u0435\u043d\u0438)" : model;
        const std::string metka_modeli = llm.model_name;   // v2.4: podpis dlya sobytij
        llm.ctx_limit = ctx_limit;

        // v1.7: лог-файл из cmdline: --log / -l / LOG_FILE рядом с -m (basename → cwd процесса)
        std::string log_arg = arg_value(args, {"--log", "-l", "-lf"});
        std::string log_path;
        if (!log_arg.empty()) {
            log_path = log_arg;
        } else {
            // cwd процесса (из /proc/PID/cwd) + serverlog.txt (convention из run.sh)
            char cwd_buf[512];
            ssize_t cwd_len = readlink((std::string("/proc/") + std::to_string(pid) + "/cwd").c_str(), cwd_buf, sizeof(cwd_buf) - 1);
            if (cwd_len > 0) {
                cwd_buf[cwd_len] = '\0';
                for (const char* nm : {"serverlog.txt", "server.log", "log.txt"}) {
                std::string cand = std::string(cwd_buf) + "/" + nm;
                std::ifstream tf(cand);
                if (tf.is_open()) { log_path = cand; break; }
            }
            }
        }
        if (!strata_engine_log.empty()) log_path = strata_engine_log;   // v2.1: Strata — engine-лог из JSON
        // v2.0: инкрементальное состояние на каждый файл лога.
        // v2.1: Strata даёт ДВА лога (engine — итоги запроса, server — живые маркеры).
        // Состояние — на каждый файл (offset/ino-защита работает поштучно), потом мёрж.
        static std::map<std::string, LlmLogState> log_states;
        struct StrataStates { LlmLogState eng, srv; };
        static std::map<std::string, StrataStates> strata_states;
        LlmLogState s;   // итоговое состояние для этой записи LLM
        bool have_state = false;
        if (!log_path.empty()) {
            if (!strata_engine_log.empty()) {
                StrataStates& ds = strata_states[strata_engine_log];
                update_llm_log(ds.eng, strata_engine_log, metka_modeli, port);
                if (!strata_server_log.empty()) update_llm_log(ds.srv, strata_server_log, metka_modeli, port);
                LlmLogState& e = ds.eng; LlmLogState& v = ds.srv;
                // v2.2i (Шеф 02.11): ctx — по свежести источника, а НЕ max(). Старый max()
                // вечно держал завышенное значение server-лога (бывший пик «of Y»),
                // даже когда реальный prompt уже сжался в разы.
                s.ctx_used = (e.ts_ctx >= v.ts_ctx) ? e.ctx_used : v.ctx_used;
                s.last_task = e.last_task;               // № запросов считает engine-лог
                s.last_truncated = e.last_truncated;
                s.spec_accept_percent = e.spec_accept_percent;
                s.cache_reuse_percent = e.cache_reuse_percent;
                s.prefill2_tps = (e.prefill2_tps > 0) ? e.prefill2_tps : v.prefill2_tps;
                s.prefill_samples = e.prefill_samples;
                // gen — из более свежего источника
                s.gen_tps = (v.ts_gen >= e.ts_gen) ? v.gen_tps : e.gen_tps;
                if (s.gen_tps <= 0) s.gen_tps = std::max(e.gen_tps, v.gen_tps);
                s.ts_gen = std::max(e.ts_gen, v.ts_gen);
                s.ts_prefill = std::max(e.ts_prefill, v.ts_prefill);
                // живые счётчики — из более свежего лога (server стримит, engine — итог)
                double act_v = std::max(v.ts_gen, v.ts_prefill), act_e = std::max(e.ts_gen, e.ts_prefill);
                const LlmLogState& fresh = (act_v >= act_e) ? v : e;
                s.live_prompt = fresh.live_prompt;
                s.live_gen = fresh.live_gen;
                // v2.2: MOE-разметка — из engine-лога (server-лог её не печатает)
                s.moe_resident = e.moe_resident ? e.moe_resident : v.moe_resident;
                s.moe_total = e.moe_total ? e.moe_total : v.moe_total;
                s.moe_place = !e.moe_place.empty() ? e.moe_place : v.moe_place;
                s.moe_cpu_prefill = (e.moe_cpu_prefill >= 0) ? e.moe_cpu_prefill : v.moe_cpu_prefill;
                s.moe_cache_gib = (e.moe_cache_gib > 0) ? e.moe_cache_gib : v.moe_cache_gib;
                // v2.3: слоты кэша — тоже из engine-лога (server-лог их не печатает)
                s.moe_cache_slots = (e.moe_cache_slots > 0) ? e.moe_cache_slots : v.moe_cache_slots;
                s.moe_auto_slots = (e.moe_auto_slots > 0) ? e.moe_auto_slots : v.moe_auto_slots;
                s.moe_vram_free_mib = (e.moe_vram_free_mib > 0) ? e.moe_vram_free_mib : v.moe_vram_free_mib;
            } else {
                LlmLogState& sref = log_states[log_path];
                update_llm_log(sref, log_path, metka_modeli, port);
                s = sref;
            }
            have_state = true;
        }
        if (have_state) {
            llm.moe = build_moe_line(s);   // v2.2: куда легли эксперты (Strata)
            // v2.2d (Шеф 02.11): те же значения структурой — компактный рендер в TUI
            if (s.moe_resident > 0) llm.moe_experts = s.moe_resident;
            if (s.moe_total > 0)    llm.moe_total = s.moe_total;
            llm.moe_place = s.moe_place;
            llm.moe_cpu_prefill = s.moe_cpu_prefill;
            if (s.moe_cache_gib > 0)     llm.moe_cache_gib = s.moe_cache_gib;
            // v2.3: честные слоты (выделено / обещано auto)
            if (s.moe_cache_slots > 0)   llm.moe_cache_slots = s.moe_cache_slots;
            if (s.moe_auto_slots > 0)    llm.moe_auto_slots = s.moe_auto_slots;
            if (s.moe_vram_free_mib > 0) llm.moe_vram_free_gib = s.moe_vram_free_mib / 1024.0;
            llm.ctx_used = s.ctx_used;                     // §6.8c: держим всё время жизни
            llm.last_task = s.last_task;   // v2.1: для Strata — счётчик завершённых запросов
            llm.last_truncated = s.last_truncated;
            llm.spec_accept_percent = s.spec_accept_percent;
            llm.cache_reuse_percent = s.cache_reuse_percent;
            llm.gen_tps = s.gen_tps;                       // при простое — замороженное среднее
            llm.prefill2_tps = s.prefill2_tps;
            if (!s.prefill_samples.empty()) {
                double sum = 0;
                for (double x : s.prefill_samples) sum += x;
                llm.prefill_tps = sum / (double)s.prefill_samples.size();
            }
            // v2.0: активная фаза — свежий маркер (tg ~каждые 3 с, prompt processing ~каждые 8 с);
            // если оба свежие — что произошло позже
            // v2.5: окно свежести не зашито — читается из файла правил разбора
            double now = steady_now();
            double age_g = now - s.ts_gen, age_p = now - s.ts_prefill;
            bool on_g = age_g < okno_gen_sek(), on_p = age_p < okno_prefill_sek();
            if (on_g && on_p) llm.active = (age_g <= age_p) ? "gen" : "prefill";
            else if (on_g) llm.active = "gen";
            else if (on_p) llm.active = "prefill";
            else llm.active = "idle";   // v2.5: маркеров свежих нет — движок говорит «idle»,
                                        // панель не выдумывает по пустой строке
            // v1.12 (Шеф 27.10): строка задачи обновляется ровно в том же цикле
            // чтения лога, что tg/progress — и красится жёлтым на ходу
            // v2.5: «idle» — не живая задача: жёлтым светим только на gen/prefill
            llm.task_live = (llm.active == "gen" || llm.active == "prefill");
            llm.task_n_live = s.live_prompt + s.live_gen;
        }

        if (llm.ctx_limit > 0)
            llm.ctx_percent = 100.0 * (llm.ctx_used < llm.ctx_limit ? llm.ctx_used : llm.ctx_limit) / llm.ctx_limit;

        // v2.2: RAM модели (RSS/VmSwap) — видно, когда вес ломится в память/своп
        {
            long mpid = pid;
            if (is_docker_llm) { long c = member_with_max_rss(pid); if (c > 0) mpid = c; }
            double r = -1, s = -1;
            if (read_status_vm(mpid, r, s)) { llm.rss_gb = r; llm.swap_gb = s; }
        }

        llms.push_back(llm);
    }
    closedir(proc);

    // v2.0: главная модель первой — с наибольшим контекстным окном (чат-модели),
    // эмбеддинги (маленький ctx) — за ними; устойчивый порядок (без прыжков по активности)
    std::stable_sort(llms.begin(), llms.end(),
                     [](const LLMStats& a, const LLMStats& b) { return a.ctx_limit > b.ctx_limit; });
    // v2.4: слежение по api за службами, которые не находятся по строке процесса
    // (роутер 8091, nvrview 8092 и всё, что записано в файле правил «следим»)
    for (const auto& w : g_spec.watch) {
        bool uzhe_est = false;
        for (const auto& l : llms) if (l.port == w.port) { uzhe_est = true; break; }
        if (uzhe_est) continue;
        std::string url = "http://127.0.0.1:" + std::to_string(w.port) + w.api;
        std::string telo, osh;
        LLMStats l;
        l.port = w.port;
        l.engine = "service";   // v2.4 (Шеф 08.12 12:2x): в sysmon подписи по-английски
        l.model_name = w.name;
        int kod = 0;
        if (http_get(url, telo, osh, &kod)) {
            l.active = "idle";   // отвечает, чисел пока нет
            int razobrannye_polya = 0;
            if (!g_spec.api_fields.empty()) {
                jsonmini::JVal koren;
                jsonmini::JParser parser(telo);
                if (parser.parse(koren) && koren.t == jsonmini::JVal::OBJ) {
                    for (const auto& para : g_spec.api_fields) {
                        double zn = json_put_ponem(koren, para.first);
                        if (zn >= 0) { stats_put(l, para.second, zn); razobrannye_polya++; }
                    }
                }
            }
            if (razobrannye_polya > 0) l.active = "up";   // отвечает и даёт числа
        } else if (kod >= 400 && kod < 500) {
            l.active = "unknown";   // порт жив, но наш путь ему не подходит (4xx)
        } else {
            l.active = "down";      // соединения не было вовсе — показываем как есть
        }
        // состояние — только числом, цвет ему подбирает панель (слов в sysmon нет)
        l.state = (l.active == "up") ? 1 : (l.active == "idle") ? 2 : (l.active == "unknown") ? 3 : 4;
        llms.push_back(l);
    }

    // v2.4: появление и исчезновение модели — событием, даже если движок не печатает
    // строк запроса (инклинг: в журнале только «engine started»)
    {
        std::map<int, std::string> nyne;
        for (const auto& l : llms) nyne[l.port] = l.model_name;
        for (const auto& para : nyne)
            if (!g_seen_models.count(para.first))
                sysmon_event("модель_появилась", para.first, para.second, "порт заговорил");
        for (const auto& para : g_seen_models)
            if (!nyne.count(para.first))
                sysmon_event("модель_исчезла", para.first, para.second, "процесса с таким портом больше нет");
        g_seen_models = nyne;
    }

}
