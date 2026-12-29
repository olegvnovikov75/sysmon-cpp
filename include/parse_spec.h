#ifndef PARSE_SPEC_H
#define PARSE_SPEC_H
// v2.4 (слово Шефа 08.12.2026 09:36): как разбирать журнал движка — лежит в файле
// sysmon-parse.json, а не в коде. Код знает только словарь полей и словарь событий;
// когда у движка меняется формат строк или появляется новый движок — правится файл,
// sysmon пересобирается только при появлении нового поля или нового события.
#include <string>
#include <vector>
#include <deque>

// v2.5 (задание Дейла 29.12.2026): окно свежести маркеров активности движка —
// сколько секунд маркер «пошла генерация» / «пошла прогрузка» считается свежим.
// Значение по умолчанию объявлено ОДНИМ местом здесь; боевое значение читается
// из файла правил (ключи «окно_гена_сек», «окно_прогрузки_сек»). Не зашивать в код.
inline constexpr double OKNO_GEN_SEK_DEFAULT = 6.0;
inline constexpr double OKNO_PREFILL_SEK_DEFAULT = 10.0;

// событие: что произошло с моделью и когда. История событий держится кольцом,
// кап берётся из файла правил («кап_событий»), по умолчанию 500.
struct SysEvent {
    double at_wall = 0.0;      // unix-время момента
    std::string at;            // готовая строка времени МСК: «08.12.2026 10:34:56»
    std::string kind;          // пуск_движка, старт_запроса, конец_запроса, обрыв_контекста, ...
    int port = 0;
    std::string model;
    std::string detail;        // числа и пояс одной строкой
};

// правило разбора одной строки журнала
struct SpecRule {
    std::string anchor;    // что искать в строке (буквальный якорь)
    std::string target;    // в какое поле писать ('' = только событие)
    std::string number;    // как брать число: «сразу» | «символ:=» | «перед:tok/s» | «нет»
    std::string event;     // какое событие выдать ('' = не выдавать)
    std::string note;      // пояс для людей и отладки
    double scale = 1.0;    // умножить после чтения (например 0..1 доля → проценты)
    double minv = -1e30;   // нижняя граница правдоподобия
    double maxv =  1e30;   // верхняя граница
};

// источник, который не находится по строке процесса: мерим по api самой модели
struct SpecWatch {
    std::string name;      // как показывать
    int port = 0;
    std::string api = "/metrics";
    std::string log;       // журнал, если есть (пусто = только api)
};

struct ParseSpec {
    bool loaded = false;
    std::string path;      // откуда прочитано
    std::string osh;       // чем не прочитано
    int version = 0;
    std::string zona;      // часовой пояс выдачи времени (например «Europe/Moscow»); пусто = машинный
    int event_cap = 500;
    int povtor_sek = 10; // как часто можно писать одно и то же событие об одной модели
    // v2.5: окно свежести маркеров активности (сек); если ключей в файле правил нет —
    // значения по умолчанию из этого заголовка
    double okno_gen_sek = OKNO_GEN_SEK_DEFAULT;
    double okno_prefill_sek = OKNO_PREFILL_SEK_DEFAULT;
    std::vector<SpecRule> rules;
    std::vector<std::pair<std::string, std::string>> api_fields;  // «engine.max_context» → «ctx_limit»
    std::vector<SpecWatch> watch;
    std::vector<std::string> engine_marks;   // признаки движка в имени процесса → имя движка
};

// читает файл правил; false — если файла нет или он разобран криво (osh объясняет)
bool spec_load(const std::string& path, ParseSpec& out);

#endif // PARSE_SPEC_H
