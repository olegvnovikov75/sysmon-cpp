#include "api.h"
#include "json_mini.h"

#include <cstdio>
#include <cstring>
#include <cctype>
#include <fstream>
#include <sstream>
#include <stdexcept>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif
#include <unistd.h>
#include <curl/curl.h>

// ---------- JSON: сериализация ----------

static std::string jesc(const std::string& s) {
    std::string r;
    r.reserve(s.size());
    for (unsigned char c : s) {
        switch (c) {
            case '"':  r += "\\\""; break;
            case '\\': r += "\\\\"; break;
            case '\n': r += "\\n"; break;
            case '\r': r += "\\r"; break;
            case '\t': r += "\\t"; break;
            default:
                if (c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); r += b; }
                else r += (char)c;
        }
    }
    return r;
}

static std::string jnum(double v) {
    char b[32];
    snprintf(b, sizeof(b), "%.6g", v);
    return b;
}

std::string collector_to_json(const Collector& c) {
    std::string j;
    j.reserve(4096);
    j += "{";
    j += "\"host\":\"" + jesc(c.host) + "\",";
    j += "\"ip\":\"" + jesc(c.ip) + "\",";                    // v2.0: основной IPv4 машины
    j += "\"ts\":\"" + jesc(c.ts) + "\",";
    j += "\"uptime_s\":" + jnum(c.uptime_s) + ",";
    j += "\"sboev_chteniya\":" + std::to_string(c.sboev_chteniya) + ",",

    j += "\"cpu\":{";
    j += "\"usage\":" + jnum(c.cpu.usage) + ",";
    j += "\"temperature\":" + jnum(c.cpu.temperature) + ",";
    j += "\"load1\":" + jnum(c.cpu.load1) + ",";
    j += "\"load5\":" + jnum(c.cpu.load5) + ",";
    j += "\"load15\":" + jnum(c.cpu.load15) + ",";
    j += "\"cores\":" + jnum(c.cpu.cores) + ",";
    j += "\"model\":\"" + jesc(c.cpu.model) + "\"";   // v2.0: закрытая кавычка — иначе JSON битый
    if (!c.cpu.core_usage.empty()) {                          // v2.0: загрузка по ядрам
        j += ",\"cores_usage\":[";
        for (size_t i = 0; i < c.cpu.core_usage.size(); i++) {
            if (i) j += ",";
            j += jnum(c.cpu.core_usage[i]);
        }
        j += "]";
    }
    j += "}";

    j += ",\"ram\":{";
    j += "\"used_gb\":" + jnum(c.ram.used_gb) + ",";
    j += "\"total_gb\":" + jnum(c.ram.total_gb) + ",";
    j += "\"usage_percent\":" + jnum(c.ram.usage_percent) + ",";
    j += "\"swap_used_gb\":" + jnum(c.ram.swap_used_gb) + ",";
    j += "\"swap_total_gb\":" + jnum(c.ram.swap_total_gb) + "}";

    j += ",\"gpus\":[";
    for (size_t i = 0; i < c.gpus.size(); i++) {
        const auto& g = c.gpus[i];
        if (i) j += ",";
        j += "{\"index\":" + jnum(g.index) + ",";
        j += "\"name\":\"" + jesc(g.name) + "\",";
        j += "\"vendor\":\"" + jesc(g.vendor) + "\",";
        j += "\"pcie\":\"" + jesc(g.pcie) + "\",";          // v2.2: статика канала (x4/x16)
        j += "\"utilization\":" + jnum(g.utilization) + ",";
        j += "\"vram_used_gb\":" + jnum(g.vram_used_gb) + ",";
        j += "\"vram_total_gb\":" + jnum(g.vram_total_gb) + ",";
        j += "\"temperature\":" + jnum(g.temperature) + ",";
        j += "\"clock_mhz\":" + jnum(g.clock_mhz) + ",";
        j += "\"power_watts\":" + jnum(g.power_watts) + "}";
    }
    j += "],\"sensors\":[";
    for (size_t i = 0; i < c.sensors.size(); i++) {
        if (i) j += ",";
        j += "{\"name\":\"" + jesc(c.sensors[i].name) + "\",";
        j += "\"temp\":" + jnum(c.sensors[i].temp) + "}";
    }
    j += "],\"disks\":[";
    for (size_t i = 0; i < c.disks.size(); i++) {
        const auto& d = c.disks[i];
        if (i) j += ",";
        j += "{\"name\":\"" + jesc(d.name) + "\",";
        j += "\"type\":\"" + jesc(d.type) + "\",";
        j += "\"size_gb\":" + jnum(d.size_gb) + ",";
        j += "\"used_gb\":" + jnum(d.used_gb) + ",";
        j += "\"total_gb\":" + jnum(d.total_gb) + ",";
        j += "\"usage_percent\":" + jnum(d.usage_percent) + ",";
        j += "\"read_mbs\":" + jnum(d.read_mbs) + ",";             // v2.2: трафик и занятость
        j += "\"write_mbs\":" + jnum(d.write_mbs) + ",";
        j += "\"busy_percent\":" + jnum(d.busy_percent) + ",";
        j += "\"by_partitions\":" + std::string(d.by_partitions ? "true" : "false") + ",";
        j += "\"fs\":\"" + jesc(d.fs) + "\",";
        j += "\"model\":\"" + jesc(d.model) + "\"}";
    }
    j += "],\"net\":{";
    j += "\"rx_mbps\":" + jnum(c.net.rx_mbps) + ",";
    j += "\"tx_mbps\":" + jnum(c.net.tx_mbps) + ",";
    j += "\"ifaces\":[";
    for (size_t i = 0; i < c.net.ifaces.size(); i++) {
        if (i) j += ",";
        j += "{\"name\":\"" + jesc(c.net.ifaces[i].name) + "\",";
        j += "\"rx_mbps\":" + jnum(c.net.ifaces[i].rx_mbps) + ",";
        j += "\"tx_mbps\":" + jnum(c.net.ifaces[i].tx_mbps) + "}";
    }
    j += "]}";

    j += ",\"llms\":[";
    for (size_t i = 0; i < c.llms.size(); i++) {
        const auto& l = c.llms[i];
        if (i) j += ",";
        j += "{\"port\":" + jnum(l.port) + ",";
        j += "\"engine\":\"" + jesc(l.engine) + "\",";            // v2.2: llama | strata
        j += "\"state\":" + jnum(l.state) + ",";   // v2.4: состояние службы (0..4), цвет подбирает панель
        j += "\"model_name\":\"" + jesc(l.model_name) + "\",";
        j += "\"ctx_limit\":" + jnum(l.ctx_limit) + ",";
        j += "\"ctx_used\":" + jnum(l.ctx_used) + ",";
        j += "\"ctx_percent\":" + jnum(l.ctx_percent) + ",";
        j += "\"gen_tps\":" + jnum(l.gen_tps) + ",";
        j += "\"prefill_tps\":" + jnum(l.prefill_tps) + ",";
        j += "\"cache_reuse_percent\":" + jnum(l.cache_reuse_percent) + ",";
        j += "\"spec_accept_percent\":" + jnum(l.spec_accept_percent) + ",";
        j += "\"prefill2_tps\":" + jnum(l.prefill2_tps) + ",";       // v1.9: чистая загрузка prompt
        j += "\"last_task\":" + std::to_string(l.last_task) + ",";   // v1.9: №task из лога
        j += "\"last_truncated\":" + std::to_string(l.last_truncated) + ",";
        j += "\"task_live\":" + std::string(l.task_live ? "1" : "0") + ",";      // v1.12
        j += "\"task_n_live\":" + std::to_string(l.task_n_live) + ",";
        j += "\"active\":\"" + jesc(l.active) + "\",";               // v2.0: "gen"|"prefill"; v2.5: +"idle" для движков
        j += "\"rss_gb\":" + jnum(l.rss_gb) + ",";                   // v2.2: RAM/своп процесса модели
        j += "\"swap_gb\":" + jnum(l.swap_gb) + ",";
        j += "\"moe\":\"" + jesc(l.moe) + "\",";                     // v2.2: куда легли эксперты (Strata)
        // v2.2d: структурированный MOE-блок (компактный TUI); старые читатели игнорируют
        j += "\"moe_experts\":" + jnum(l.moe_experts) + ",";
        j += "\"moe_total\":" + jnum(l.moe_total) + ",";
        j += "\"moe_place\":\"" + jesc(l.moe_place) + "\",";
        j += "\"moe_cpu_prefill\":" + jnum(l.moe_cpu_prefill) + ",";
        j += "\"moe_cache_gb\":" + jnum(l.moe_cache_gib) + ",";
        // v2.3: аддитивно — реальные слоты expert cache (выделено / оценка auto)
        j += "\"moe_cache_slots\":" + jnum(l.moe_cache_slots) + ",";
        j += "\"moe_auto_slots\":" + jnum(l.moe_auto_slots) + ",";
        j += "\"moe_vram_free_gb\":" + jnum(l.moe_vram_free_gib) + "}";
    }
    j += "]";   // закрыли список моделей — события идут отдельным разделом
    // v2.4: события разбора (кольцо; в выдачу — последние 200) и сведения о файле правил
    j += ",\"events\":[";
    const std::deque<SysEvent>& evs = sysmon_events();
    size_t nachalo = (evs.size() > 200) ? (evs.size() - 200) : 0;
    for (size_t i = nachalo; i < evs.size(); i++) {
        const SysEvent& e = evs[i];
        if (i > nachalo) j += ",";
        j += "{\"at\":\"" + jesc(e.at) + "\",\"at_wall\":" + std::to_string((long long)e.at_wall) +
             ",\"kind\":\"" + jesc(e.kind) + "\",\"port\":" + std::to_string(e.port) +
             ",\"model\":\"" + jesc(e.model) + "\",\"detail\":\"" + jesc(e.detail) + "\"}";
    }
    j += "]";
    const ParseSpec& sp = sysmon_spec();
    j += ",\"parse_spec\":{\"file\":\"" + jesc(sp.path) + "\",\"loaded\":" + (sp.loaded ? "true" : "false") +
         ",\"version\":" + std::to_string(sp.version) + ",\"rules\":" + std::to_string((int)sp.rules.size()) +
         ",\"watch\":" + std::to_string((int)sp.watch.size()) + ",\"cap\":" + std::to_string(sp.event_cap) +
         ",\"error\":\"" + jesc(sp.osh) + "\"}";
    j += "}";
    return j;
}

// ---------- JSON: минимальный парсер (рекурсивный спуск) ----------

namespace {
using jsonmini::JVal;
using jsonmini::JParser;
} // namespace

bool json_to_collector(const std::string& json, Collector& out, std::string& err) {
    JVal root;
    JParser p(json);
    if (!p.parse(root)) { err = "JSON: ошибка парсинга"; return false; }
    if (root.t != JVal::OBJ) { err = "JSON: ожидается объект"; return false; }

    out.host = root.getstr("host");
    out.ip = root.getstr("ip");           // v2.0 (отсутствует у старых серверов — пусто)
    out.ts = root.getstr("ts");
    out.uptime_s = root.getnum("uptime_s", 0);

    if (const JVal* cpu = root.find("cpu")) {
        out.cpu.usage = cpu->getnum("usage", 0);
        out.cpu.temperature = cpu->getnum("temperature", -1);
        out.cpu.load1 = cpu->getnum("load1", 0);
        out.cpu.load5 = cpu->getnum("load5", 0);
        out.cpu.load15 = cpu->getnum("load15", 0);
        out.cpu.cores = (int)cpu->getnum("cores", 0);
        out.cpu.model = cpu->getstr("model");
        out.cpu.core_usage.clear();        // v2.0
        if (const JVal* cu = cpu->find("cores_usage"); cu && cu->t == JVal::ARR)
            for (const auto& e : cu->arr)
                if (e.t == JVal::NUM) out.cpu.core_usage.push_back(e.num);
    }
    if (const JVal* ram = root.find("ram")) {
        out.ram.used_gb = ram->getnum("used_gb", 0);
        out.ram.total_gb = ram->getnum("total_gb", 0);
        out.ram.usage_percent = ram->getnum("usage_percent", 0);
        out.ram.swap_used_gb = ram->getnum("swap_used_gb", 0);
        out.ram.swap_total_gb = ram->getnum("swap_total_gb", 0);
    }

    out.gpus.clear();
    if (const JVal* g = root.find("gpus"); g && g->t == JVal::ARR)
        for (const auto& e : g->arr) {
            GPUStats s;
            s.index = (int)e.getnum("index", 0);
            s.name = e.getstr("name");
            s.vendor = e.getstr("vendor");
            s.pcie = e.getstr("pcie");            // v2.2 (у старых серверов — пусто)
            s.utilization = e.getnum("utilization", -1);
            s.vram_used_gb = e.getnum("vram_used_gb", 0);
            s.vram_total_gb = e.getnum("vram_total_gb", 0);
            s.temperature = e.getnum("temperature", -1);
            s.clock_mhz = e.getnum("clock_mhz", -1);
            s.power_watts = e.getnum("power_watts", -1);
            out.gpus.push_back(s);
        }

    out.sensors.clear();
    if (const JVal* s = root.find("sensors"); s && s->t == JVal::ARR)
        for (const auto& e : s->arr) {
            SensorStats st;
            st.name = e.getstr("name");
            st.temp = e.getnum("temp", -1);
            out.sensors.push_back(st);
        }

    out.disks.clear();
    if (const JVal* d = root.find("disks"); d && d->t == JVal::ARR)
        for (const auto& e : d->arr) {
            DiskStats ds;
            ds.name = e.getstr("name");
            ds.type = e.getstr("type");
            ds.size_gb = e.getnum("size_gb", 0);
            ds.used_gb = e.getnum("used_gb", -1);
            ds.total_gb = e.getnum("total_gb", 0);
            ds.usage_percent = e.getnum("usage_percent", -1);
            ds.read_mbs = e.getnum("read_mbs", -1);          // v2.2
            ds.write_mbs = e.getnum("write_mbs", -1);
            ds.busy_percent = e.getnum("busy_percent", -1);
            ds.by_partitions = e.getnum("by_partitions", 0) > 0.5;
            ds.fs = e.getstr("fs");
            ds.model = e.getstr("model");
            out.disks.push_back(ds);
        }

    if (const JVal* net = root.find("net")) {
        out.net.rx_mbps = net->getnum("rx_mbps", 0);
        out.net.tx_mbps = net->getnum("tx_mbps", 0);
        out.net.ifaces.clear();
        if (const JVal* ifs = net->find("ifaces"); ifs && ifs->t == JVal::ARR)
            for (const auto& e : ifs->arr) {
                NetStats::Iface ic;
                ic.name = e.getstr("name");
                ic.rx_mbps = e.getnum("rx_mbps", 0);
                ic.tx_mbps = e.getnum("tx_mbps", 0);
                out.net.ifaces.push_back(ic);
            }
    }

    out.llms.clear();
    if (const JVal* l = root.find("llms"); l && l->t == JVal::ARR)
        for (const auto& e : l->arr) {
            LLMStats ls;
            ls.port = (int)e.getnum("port", 0);
            ls.engine = e.getstr("engine");       // v2.2 (у старых серверов пусто → llama)
            if (ls.engine.empty()) ls.engine = "llama";
            ls.model_name = e.getstr("model_name");
            ls.ctx_limit = (int)e.getnum("ctx_limit", 0);
            ls.ctx_used = (int)e.getnum("ctx_used", 0);
            ls.ctx_percent = e.getnum("ctx_percent", -1);
            ls.gen_tps = e.getnum("gen_tps", -1);
            ls.prefill_tps = e.getnum("prefill_tps", -1);
            // §6.8c: держим предыдущее при недоступности (не обнуляем: статистика за сессию)
            double crp = e.getnum("cache_reuse_percent", -1);
            ls.cache_reuse_percent = (crp >= 0) ? crp : ls.cache_reuse_percent;
            double sap = e.getnum("spec_accept_percent", -1);
            ls.spec_accept_percent = (sap >= 0) ? sap : ls.spec_accept_percent;
            double p2 = e.getnum("prefill2_tps", -1);                 // v1.9
            ls.prefill2_tps = (p2 > 0) ? p2 : ls.prefill2_tps;        // держим предыдущее при недоступности
            ls.last_task = (int)e.getnum("last_task", 0);
            ls.last_truncated = (int)e.getnum("last_truncated", -1);   // v1.9: №task/trunc из лога
            ls.task_live = e.getnum("task_live", 0) != 0;              // v1.12 (старый удалённый — как пауза)
            ls.task_n_live = (int)e.getnum("task_n_live", ls.ctx_used);
            ls.state = (int)e.getnum("state", 0);                  // v2.4 (у старого сервера — 0)
            ls.active = e.getstr("active");                            // v2.0: gen/prefill/"
            ls.rss_gb = e.getnum("rss_gb", -1);                        // v2.2
            ls.swap_gb = e.getnum("swap_gb", -1);
            ls.moe = e.getstr("moe");
            // v2.2d: структурированный MOE (нет у старых серверов → -1, TUI откатится на строку)
            ls.moe_experts = (int)e.getnum("moe_experts", -1);
            ls.moe_total = (int)e.getnum("moe_total", -1);
            ls.moe_place = e.getstr("moe_place");
            ls.moe_cpu_prefill = (int)e.getnum("moe_cpu_prefill", -1);
            ls.moe_cache_gib = e.getnum("moe_cache_gb", -1);
            ls.moe_cache_slots = (int)e.getnum("moe_cache_slots", -1);   // v2.3 (старый сервер → -1)
            ls.moe_auto_slots = (int)e.getnum("moe_auto_slots", -1);
            ls.moe_vram_free_gib = e.getnum("moe_vram_free_gb", -1);
            out.llms.push_back(ls);
        }

    return true;
}

// ---------- HTTP-сервер ----------

void ApiServer::set_snapshot(const std::string& json) {
    std::lock_guard<std::mutex> lk(mu_);
    snap_ = json;
}

bool ApiServer::start(int port, std::string& err) {
    fd_ = socket(AF_INET, SOCK_STREAM, 0);
    if (fd_ < 0) { err = "socket"; return false; }
    int on = 1;
#ifdef _WIN32
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, (const char*)&on, sizeof(on));
#else
    setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
#endif
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);
    if (bind(fd_, (sockaddr*)&addr, sizeof(addr)) < 0) { err = "bind :" + std::to_string(port); return false; }
    if (listen(fd_, 8) < 0) { err = "listen"; return false; }
    run_ = true;
    th_ = std::thread([this] { loop(); });
    return true;
}

void ApiServer::loop() {
    while (run_) {
        int cfd = accept(fd_, nullptr, nullptr);
        if (cfd < 0) { if (run_) continue; break; }
        std::thread([cfd, this] {
            // читаем запрос до конца заголовка (или 8K)
            char buf[8192];
            size_t n = 0;
            while (n < sizeof(buf) - 1) {
#ifdef _WIN32
                // mingw/wine: read() на SOCKET ведёт себя ненадёжно — только recv()
                int r = recv(cfd, buf + n, (int)(sizeof(buf) - 1 - n), 0);
#else
                ssize_t r = read(cfd, buf + n, sizeof(buf) - 1 - n);
#endif
                if (r <= 0) break;
                n += (size_t)r;
                if (n >= 4 && buf[n-4] == '\r' && buf[n-3] == '\n' &&
                    buf[n-2] == '\r' && buf[n-1] == '\n') break;
            }
            std::string snap;
            { std::lock_guard<std::mutex> lk(mu_); snap = snap_; }
            std::string resp = "HTTP/1.1 200 OK\r\n"
                               "Content-Type: application/json; charset=utf-8\r\n"
                               "Content-Length: " + std::to_string(snap.size()) + "\r\n"
                               "Connection: close\r\n\r\n" + snap;
            size_t off = 0;
            while (off < resp.size()) {
#ifdef _WIN32
                int w = send(cfd, resp.data() + off, (int)(resp.size() - off), 0);
#else
                ssize_t w = write(cfd, resp.data() + off, resp.size() - off);
#endif
                if (w <= 0) break;
                off += (size_t)w;
            }
#ifdef _WIN32
            closesocket(cfd);
#else
            close(cfd);
#endif
        }).detach();
    }
}

void ApiServer::stop() {
    run_ = false;
#ifdef _WIN32
    if (fd_ >= 0) { shutdown(fd_, SD_BOTH); closesocket(fd_); fd_ = -1; }
#else
    if (fd_ >= 0) { shutdown(fd_, SHUT_RDWR); close(fd_); fd_ = -1; }
#endif
    if (th_.joinable()) th_.join();
}

// ---------- Клиент ----------

static size_t curl_write_cb(char* ptr, size_t size, size_t nmemb, void* ud) {
    std::string* s = static_cast<std::string*>(ud);
    s->append(ptr, size * nmemb);
    return size * nmemb;
}

bool http_get(const std::string& url, std::string& telo, std::string& osh, int* kod_otveta) {
    telo.clear();
    CURL* curl = curl_easy_init();
    if (!curl) { osh = "curl не поднялся"; return false; }
    std::string body;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 1500L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 800L);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (kod_otveta) *kod_otveta = (int)code;      // 0 — соединения не было вовсе
    if (rc != CURLE_OK) { osh = curl_easy_strerror(rc); return false; }
    if (code / 100 != 2) { osh = "ответ " + std::to_string(code); return false; }
    telo = body;
    return true;
}

bool fetch_remote(const std::string& hostport, Collector& out, std::string& err) {
    std::string h = hostport, p = std::to_string(API_PORT_DEFAULT);
    size_t c = hostport.rfind(':');
    if (c != std::string::npos && c + 1 < hostport.size()) {
        h = hostport.substr(0, c);
        p = hostport.substr(c + 1);
    }
    std::string url = "http://" + h + ":" + p + "/";
    std::string body;
    CURL* curl = curl_easy_init();
    if (!curl) { err = "curl init"; return false; }
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 2500L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 1500L);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) { err = curl_easy_strerror(rc); return false; }
    if (code != 200) { err = "HTTP " + std::to_string(code); return false; }
    return json_to_collector(body, out, err);
}
