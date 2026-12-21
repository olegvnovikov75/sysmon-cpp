#ifndef COLLECTOR_H
#define COLLECTOR_H

#include <string>
#include <vector>
#include <map>
#include <deque>
#include <cstdint>
#include <tuple>
#include "parse_spec.h"

struct CPUStats {
    double usage = 0.0;
    double temperature = -1.0;   // -1 = не найдено
    double load1 = 0.0, load5 = 0.0, load15 = 0.0;
    int cores = 0;
    std::string model;           // из /proc/cpuinfo "model name"
    std::vector<double> core_usage;   // v2.0: загрузка каждого ядра 0..100 (пусто = нет данных)
};

struct RAMStats {
    double used_gb = 0.0;
    double total_gb = 0.0;
    double usage_percent = 0.0;
    double swap_used_gb = 0.0;
    double swap_total_gb = 0.0;
};

struct GPUStats {
    int index = 0;
    std::string name;
    std::string vendor;          // "nvidia" | "amd"
    std::string pcie;            // v2.1: статика канала — "PCIe1 x16 (max 3 x16)" (пусто = нет данных)
    double utilization = -1.0;   // -1 = n/a
    double vram_used_gb = 0.0;
    double vram_total_gb = 0.0;
    double temperature = -1.0;
    double clock_mhz = -1.0;
    double power_watts = -1.0;
};

struct SensorStats {
    std::string name;   // "nvme Composite", "eno1 PHY Temperature"
    double temp = -1.0;
};

struct DiskStats {
    std::string name;      // "sda", "nvme0n1"
    std::string type;      // "HDD" | "SSD" | "NVMe"
    double size_gb = 0.0;
    double used_gb = -1.0;  // -1 = не определено (нет ФС на диске)
    double total_gb = 0.0;
    double usage_percent = -1.0;
    double read_mbs = -1.0;   // v2.1: MB/s чтение (дельта /proc/diskstats; -1 = первый кадр)
    double write_mbs = -1.0;  // v2.1: MB/s запись
    double busy_percent = -1.0; // v2.1: % времени диск был занят IO
    bool by_partitions = false; // нет смонтированной ФС — занятость по партициям
    std::string fs;            // типы ФС на партициях (blkid), напр. "ntfs"
    std::string model;     // из sysfs (может быть пуст)
};

// Сглаживание метрики: среднее из последних 5 замеров;
// после того как среднее ушло в 0 — показываем последнее ненулевое
// значение ещё 60 секунд (нули неприятно видеть и неинформативны)
struct Smooth5 {
    static constexpr double HOLD_SEC = 60.0;
    std::deque<double> w;
    double last_nz = -1.0;
    double last_nz_ts = 0.0;   // steady-время последнего ненулевого значения
    double update(double v, double now) {
        w.push_back(v);
        if (w.size() > 5) w.pop_front();
        double mean = 0.0;
        for (double x : w) mean += x;
        mean /= (double)w.size();
        if (mean > 0.0) { last_nz = mean; last_nz_ts = now; return mean; }
        if (last_nz > 0.0 && (now - last_nz_ts) < HOLD_SEC) return last_nz;
        return 0.0;
    }
};

struct NetStats {
    struct Iface {
        std::string name;
        double rx_mbps = 0.0;
        double tx_mbps = 0.0;
    };
    std::vector<Iface> ifaces;   // только активные (UP)
    double rx_mbps = 0.0;        // сумма
    double tx_mbps = 0.0;
};

// v1.8: все метрики — только из лога llama-server (/metrics-источник удалён);
// busy_slots/requests_processing/metrics_ok убраны
struct LLMStats {
    int port = 0;
    std::string engine = "llama";      // v2.1: "llama" | "strata" — движок (заголовок панели)
    std::string model_name;
    int ctx_limit = 0;           // из cmdline: -c / --ctx-size (0 = не задано)
    int ctx_used = 0;            // лог: 'stop processing: n_tokens = X'
    double ctx_percent = -1.0;   // -1 = нельзя посчитать
    double gen_tps = -1.0;       // v1.9c: decode gen (лог: 'tg = X t/s')
    double prefill_tps = -1.0;   // лог: 'prompt eval time = A ms / B tokens' → B/A*1000
    double cache_reuse_percent = -1.0;  // лог: 'LCP similarity, sim_best = X'
    double spec_accept_percent = -1.0;  // лог: 'draft acceptance rate = ... (Y / Z)'
    double prefill2_tps = -1.0;         // v1.9: prefill из 'prompt eval time' (генерация/короткий prompt), отдельно от загрузки
    int last_task = 0;                  // v1.9: №task из 'stop processing' (последний в окне лога)
    int last_truncated = -1;            // v1.9: truncated из 'stop processing'
    int task_n_live = 0;                // v1.12: живой n_t текущей задачи (прогресс префилла + n_gen)
    bool task_live = false;             // v1.12: задача идёт прямо сейчас (строка жёлтая)
    std::string active;                 // v2.0: "gen" | "prefill" | "" — что модель делает СЕЙЧАС
    // v2.4 (Шеф 08.12 12:2x): состояние службы из слежения по api — ЦВЕТОМ, без слов:
    // 0 = нет данных, 1 = отвечает и даёт числа, 2 = отвечает, чисел нет,
    // 3 = порт жив, но наш путь ему не подходит (4xx), 4 = не отвечает
    int state = 0;
    // v2.1: RSS/VmSwap процесса модели (/proc/PID/status; -1 = недоступно, напр. root-контейнер)
    double rss_gb = -1.0;
    double swap_gb = -1.0;
    // v2.1: MOE-размещение (Strata, из engine-лога при старте; пусто = нет данных)
    std::string moe;                    // готовая строка: "experts 24576/24576 on GPU · CPU-prefill off · VRAM free 1.3 Gb"
    // v2.2d (Шеф 02.11): те же числа структурой — чтобы TUI рисовал компактно и не парсил строку.
    // Старый удалённый сервер их не отдаёт → -1/пусто → TUI откатывается на moe_rows(l.moe).
    int moe_experts = -1;               // резидентных экспертов
    int moe_total = -1;                 // всего экспертов
    std::string moe_place;              // "GPU" | "host"
    int moe_cpu_prefill = -1;           // -1 неизвестно, 0 выключен, 1 включён
    double moe_cache_gib = -1.0;        // expert cache
    // v2.3: ЧЕСТНЫЕ слоты кэша: сколько движок реально выделил («expert cache N slots»)
    // и сколько обещал «expert cache auto: … -> N slots» (оценка по свободному VRAM).
    // 24576 в панели — это ВСЕГИДА полное число экспертов модели, а не то, что влезло.
    int moe_cache_slots = -1;
    int moe_auto_slots = -1;
    double moe_vram_free_gib = -1.0;    // остаток VRAM (в TUI больше не рисуется — видно в GPU-панели)
};

class Collector {
public:
    Collector();

    void collect();             // один проход по всем источникам

    CPUStats cpu;
    RAMStats ram;
    std::vector<GPUStats> gpus;
    std::vector<SensorStats> sensors;  // hwmon-датчики кроме CPU/GPU (NVMe, NIC, ...)
    std::vector<DiskStats> disks;      // целые диски (без партиций)
    NetStats net;
    std::vector<LLMStats> llms;

    // метаданные снимка (для API/консолидации)
    std::string host;      // hostname
    std::string ip;        // v2.0: основной IPv4 машины (для шапки панели)
    std::string ts;        // время снимка (дд.мм.гггг чч:мм:сс)
    double uptime_s = 0.0;
    // Считает, сколько разделов за цикл пришлось пропустить из-за сбоя чтения
    // (исключение filebuf, когда файл /proc исчезает прямо во время чтения).
    // Без счёта такой сбой обрывает программу аварийно.
    int sboev_chteniya = 0;

    void collect_fast();    // v2.0: только CPU + LLM — суб-рефреш TUI (реалтайв gen/prefill)

private:
    bool first_cpu_ = true;
    uint64_t prev_cpu_idle_ = 0;
    uint64_t prev_cpu_total_ = 0;
    std::vector<std::pair<uint64_t, uint64_t>> prev_core_;   // v2.0: (idle,total) по ядрам
    double prev_net_ts_ = 0.0;
    std::map<std::string, std::pair<uint64_t, uint64_t>> prev_net_;  // iface -> (rx,tx)
    // v2.1: дельты /proc/diskstats — disk -> (rsector, wsector, io_ms, wall)
    // v2.2: диск — прошлый кадр для дельт: sectors_read, sectors_written, io_ms,
    // steady-время, и флаг «есть ли поле busy» (1/−1)
    std::map<std::string, std::tuple<uint64_t, uint64_t, uint64_t, double, double>> prev_disk_;



    void collect_cpu();
    void collect_ram();
    void collect_gpu();
    void collect_sensors();
    void collect_disks();
    void collect_net();
    void collect_llm();

    static double cpu_temperature();
};

// v2.4: файл правил разбора и кольцо событий разбора
void sysmon_set_spec_path(const std::string& put);
const std::deque<SysEvent>& sysmon_events();
const ParseSpec& sysmon_spec();
void sysmon_event(const std::string& vid, int port, const std::string& model, const std::string& podrobnosti);

// v2.0: основной IPv4 машины (UDP-connect трюк без отправки пакетов; peer —
// желаемый адрес назначения, пустой → дефолтный маршрут; fallback — getaddrinfo)
std::string primary_ip(const std::string& peer);

#endif // COLLECTOR_H
