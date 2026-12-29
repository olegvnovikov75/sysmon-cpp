// v2.4: читатель файла правил разбора (sysmon-parse.json). Правила применяются
// в collector.cpp; здесь только чтение файла и проверка, что поле и событие известны.
#include "parse_spec.h"
#include "json_mini.h"

#include <fstream>
#include <sstream>
#include <set>

// словарь полей, которые умеет заполнять код. Новое поле = правка кода (и пересборка),
// новая строка в журнале = правка файла правил.
static const std::set<std::string>& known_fields() {
    static const std::set<std::string> f = {
        "ctx_used", "gen_tps", "prefill2_tps", "cache_reuse_percent",
        "spec_accept_percent", "last_task", "last_truncated", "live_prompt", "live_gen",
        "moe_resident", "moe_total", "moe_place", "moe_cpu_prefill", "moe_cache_gib",
        "moe_cache_slots", "moe_auto_slots", "moe_vram_free_mib"
    };
    return f;
}

// словарь событий, которые умеет выдавать код
static const std::set<std::string>& known_events() {
    static const std::set<std::string> e = {
        "пуск_движка", "остановка_движка", "старт_запроса", "конец_запроса",
        "обрыв_контекста", "смена_окна", "приём_спекуляции", "загрузка_весов",
        "модель_появилась", "модель_исчезла"
    };
    return e;
}

static std::string get_s(const jsonmini::JVal& v, const char* key, const std::string& def = "") {
    const jsonmini::JVal* p = v.find(key);
    return (p && p->t == jsonmini::JVal::STR) ? p->str : def;
}

static double get_n(const jsonmini::JVal& v, const char* key, double def = 0.0) {
    const jsonmini::JVal* p = v.find(key);
    return (p && p->t == jsonmini::JVal::NUM) ? p->num : def;
}

bool spec_load(const std::string& path, ParseSpec& out) {
    out.osh.clear();
    std::ifstream f(path);
    if (!f.is_open()) { out.osh = "файла правил нет: " + path; return false; }
    std::stringstream ss;
    // Чтение целиком может бросить исключение filebuf, если файл исчез во время
    // чтения; правила не должны ронять надзор - просто отказываемся от файла.
    try {
        ss << f.rdbuf();
    } catch (const std::exception&) {
        out.osh = "файл правил не прочитался: " + path;
        return false;
    }
    if (ss.str().empty()) { out.osh = "файл правил пуст: " + path; return false; }
    std::string body = ss.str();

    jsonmini::JVal root;
    jsonmini::JParser p(body);
    if (!p.parse(root) || root.t != jsonmini::JVal::OBJ) {
        out.osh = "файл правил не разобрался как объект: " + path;
        return false;
    }

    out.path = path;
    out.version = (int)get_n(root, "версия", 1);
    out.event_cap = (int)get_n(root, "кап_событий", 500);
    out.zona = get_s(root, "часовой_пояс");   // «Europe/Moscow» — локализация как в настройках машины
    if (out.event_cap < 10) out.event_cap = 10;
    out.povtor_sek = (int)get_n(root, "повтор_события_сек", 10);
    if (out.povtor_sek < 0) out.povtor_sek = 0;

    // v2.5: окно свежести маркеров активности — из файла правил; нет ключа или число
    // неправдоподобное — значение по умолчанию из parse_spec.h (оно же в структуре)
    out.okno_gen_sek = get_n(root, "окно_гена_сек", OKNO_GEN_SEK_DEFAULT);
    if (out.okno_gen_sek < 0.5 || out.okno_gen_sek > 600) out.okno_gen_sek = OKNO_GEN_SEK_DEFAULT;
    out.okno_prefill_sek = get_n(root, "окно_прогрузки_сек", OKNO_PREFILL_SEK_DEFAULT);
    if (out.okno_prefill_sek < 0.5 || out.okno_prefill_sek > 600) out.okno_prefill_sek = OKNO_PREFILL_SEK_DEFAULT;

    const jsonmini::JVal* rules = root.find("правила");
    if (rules && rules->t == jsonmini::JVal::ARR) {
        for (const auto& r : rules->arr) {
            if (r.t != jsonmini::JVal::OBJ) continue;
            SpecRule sr;
            sr.anchor = get_s(r, "якорь");
            sr.target = get_s(r, "поле");
            sr.number = get_s(r, "число", "сразу");
            sr.event  = get_s(r, "событие");
            sr.note   = get_s(r, "пояс");
            sr.scale  = get_n(r, "умножить", 1.0);
            if (r.find("мин")) sr.minv = get_n(r, "мин", -1e30);
            if (r.find("макс")) sr.maxv = get_n(r, "макс", 1e30);
            if (sr.anchor.empty()) { out.osh = "правило без якоря"; continue; }
            if (!sr.target.empty() && !known_fields().count(sr.target)) {
                out.osh = "неизвестное поле в правиле: " + sr.target;
                continue;                       // правило пропускаем, остальное читаем
            }
            if (!sr.event.empty() && !known_events().count(sr.event)) {
                out.osh = "неизвестное событие в правиле: " + sr.event;
                continue;
            }
            out.rules.push_back(sr);
        }
    }

    const jsonmini::JVal* apif = root.find("апи_поля");
    if (apif && apif->t == jsonmini::JVal::ARR) {
        for (const auto& r : apif->arr) {
            if (r.t != jsonmini::JVal::OBJ) continue;
            std::string iz = get_s(r, "из"), v = get_s(r, "в");
            if (iz.empty() || v.empty()) continue;
            if (!known_fields().count(v)) { out.osh = "неизвестное поле в апи_поля: " + v; continue; }
            out.api_fields.push_back({iz, v});
        }
    }

    const jsonmini::JVal* watch = root.find("следим");
    if (watch && watch->t == jsonmini::JVal::ARR) {
        for (const auto& r : watch->arr) {
            if (r.t != jsonmini::JVal::OBJ) continue;
            SpecWatch sw;
            sw.name = get_s(r, "имя");
            sw.port = (int)get_n(r, "порт", 0);
            sw.api  = get_s(r, "api", "/metrics");
            sw.log  = get_s(r, "лог");
            if (sw.port <= 0) continue;
            if (sw.name.empty()) sw.name = std::to_string(sw.port);
            out.watch.push_back(sw);
        }
    }

    const jsonmini::JVal* eng = root.find("движки");
    if (eng && eng->t == jsonmini::JVal::ARR) {
        for (const auto& r : eng->arr) {
            if (r.t != jsonmini::JVal::OBJ) continue;
            std::string priznak = get_s(r, "признак"), imya = get_s(r, "имя");
            if (priznak.empty() || imya.empty()) continue;
            out.engine_marks.push_back(priznak + "\t" + imya);
        }
    }

    out.loaded = !out.rules.empty() || !out.watch.empty() || !out.api_fields.empty();
    if (!out.loaded && out.osh.empty()) out.osh = "в файле правил нет ни правил, ни слежения";
    return out.loaded;
}
