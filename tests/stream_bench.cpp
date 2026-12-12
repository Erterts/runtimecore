#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <queue>
#include <thread>
#include <mutex>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <shared_mutex>
#include <memory>
#include "globals.hpp"
#include "graph_struct.hpp"
#include "json_io.hpp"
#include "detect.hpp"
#include "detect_state.hpp"
#include "flag_change.hpp"
#include "delta_cache.hpp"
#include "tmpfs.hpp"

#include <nlohmann/json.hpp>

// Глобальные объекты ядра R3E
std::shared_mutex g_pid_mtx;
StubWheel         g_wheel;
ExecIndex         g_exec_index;
DeltaCache        g_delta;

using Clock = std::chrono::steady_clock;

struct StreamPacket {
    std::string payload;
    int64_t     emit_time_ns{0}; // Момент появления события (для честного замера End-to-End задержки)
};

struct StreamReport {
    std::string engine_name;
    double      e2e_p50_us{0.0};    // Медианная сквозная задержка (мкс)
    double      e2e_p99_us{0.0};    // 99-й перцентиль сквозной задержки (мкс)
    double      e2e_max_ms{0.0};    // Пиковая задержка / фриз очереди (мс)
    double      cpu_usage_pct{0.0}; // Нагрузка на CPU при потоке 10k ev/s (%)
    double      ui_jitter_ms{0.0};  // Джиттер периода обновления UI (отклонение от 100 мс)
    std::size_t ui_traffic_kb{0};   // Объём данных, отправленных на UI
};
inline std::string inject_emit_ts(std::string tpl, int64_t emit_ns) {
    // Заменяем или дописываем метку времени в конец JSON-объекта для сквозного замера E2E
    if (!tpl.empty() && tpl.back() == '}') {
        tpl.pop_back();
        tpl += ",\"_bench_emit_ns\":" + std::to_string(emit_ns) + "}";
    }
    return tpl;
}

inline int64_t extract_emit_ts(const std::string& line) {
    const std::string key = "\"_bench_emit_ns\":";
    const auto pos = line.rfind(key);
    if (pos == std::string::npos) return 0;
    return std::strtoll(line.c_str() + pos + key.size(), nullptr, 10);
}
// ============================================================================
// 1. НАИВНЫЙ ПОТОКОВЫЙ ДВИЖОК (Baseline: 1 поток, DOM, Heap, Sweep, Full Dump)
// ============================================================================

class NaiveStreamEngine {
public:
    struct Node {
        Pid              pid{0};
        Pid              ppid{0};
        int64_t          ts{0};
        Flag             flag{Flag::Clean};
        std::string      exec_id;
        std::string      binary;
        std::vector<Pid> children;
    };

    StreamReport run(const std::vector<std::string>& templates, int rate_ev_s, int duration_s) {
        const char* in_dir  = std::getenv("RR_IN_DIR");
        const char* out_dir = std::getenv("RR_OUT_DIR");
        const char* in_file = std::getenv("RR_IN_FILE");

        const std::string base_in_dir = in_dir ? in_dir : (
#ifdef _WIN32
            "C:\\dev\\runtimecore\\shm"
#else
            "/dev/shm/radar_in"
#endif
        );
        const std::string base_out_dir = out_dir ? out_dir : base_in_dir;
        const std::string log_path     = base_in_dir + "/" + (in_file ? in_file : "tetragon.log");
        const std::string out_json     = base_out_dir + "/naive_full_dump.json";

        // Очищаем входной лог перед стартом наивного теста
        {
            std::ofstream trunc_out(log_path, std::ios::binary | std::ios::trunc);
        }

        std::unordered_map<Pid, Node> graph;
        std::vector<double>           e2e_latencies_us;
        std::vector<double>           ui_intervals_ms;

        const std::size_t total_events = static_cast<std::size_t>(rate_ev_s * duration_s);
        e2e_latencies_us.reserve(total_events);

        std::atomic<bool> producer_done{false};

        const auto t_origin = Clock::now();
        auto now_ns = [&]() -> int64_t {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t_origin).count();
        };

        // ПРОДЬЮСЕР: дописывает 10 000 ev/s батчами каждые 10 мс в файл
        std::thread producer([&]() {
            constexpr int     batch_ms   = 10;
            const std::size_t batch_size = static_cast<std::size_t>((rate_ev_s * batch_ms) / 1000);
            std::size_t       sent       = 0;

            std::ofstream stream_out(log_path, std::ios::binary | std::ios::app);

            while (sent < total_events) {
                const int64_t t_emit = now_ns();
                std::string chunk;
                chunk.reserve(batch_size * 2600);

                for (std::size_t b = 0; b < batch_size && sent < total_events; ++b, ++sent) {
                    chunk += inject_emit_ts(templates[sent % templates.size()], t_emit);
                    chunk += '\n';
                }

                stream_out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                stream_out.flush();

                const double target_s = static_cast<double>(sent) / static_cast<double>(rate_ev_s);
                const double actual_s = static_cast<double>(now_ns()) / 1e9;
                if (target_s - actual_s > 0.0005) {
                    std::this_thread::sleep_for(std::chrono::duration<double>(target_s - actual_s));
                }
            }
            producer_done.store(true, std::memory_order_release);
        });

        // ПОТРЕБИТЕЛЬ (Монолитный наивный поток с файловым I/O)
        double         active_cpu_ns  = 0.0;
        std::size_t    total_ui_bytes = 0;
        int64_t        last_ui_ns     = now_ns();
        int64_t        seq_ts         = 1'000'000;
        std::size_t    read_count     = 0;
        std::streampos read_pos       = 0;

        while (read_count < total_events) {
            std::ifstream in(log_path, std::ios::binary);
            if (!in.is_open()) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                continue;
            }
            in.seekg(read_pos);

            std::string line;
            bool got_any = false;
            const int64_t cpu_t0 = now_ns();

            while (std::getline(in, line)) {
                if (in.eof()) break; // Ждём завершения записи строки (\n)
                read_pos = in.tellg();
                got_any  = true;

                if (!line.empty() && line.back() == '\r') line.pop_back();
                const int64_t emit_ts = extract_emit_ts(line);

                // 1. DOM-парсинг в куче
                const auto j = nlohmann::json::parse(line, nullptr, false);
                if (!j.is_discarded() && j.contains("process_exec")) {
                    const auto& proc = j["process_exec"]["process"];
                    const Pid   pid  = proc.value("pid", static_cast<Pid>(0));
                    Pid         ppid = 0;
                    if (j["process_exec"].contains("parent")) {
                        ppid = j["process_exec"]["parent"].value("pid", static_cast<Pid>(0));
                    }

                    if (pid != 0) {
                        auto& n   = graph[pid];
                        n.pid     = pid;
                        n.ppid    = (ppid == pid) ? 0 : ppid;
                        n.ts      = ++seq_ts;
                        n.flag    = Flag::Clean;
                        n.exec_id = proc.value("exec_id", std::string{});
                        n.binary  = proc.value("binary", std::string{});

                        if (n.ppid != 0) {
                            auto& p = graph[n.ppid];
                            if (p.pid == 0) {
                                p.pid  = n.ppid;
                                p.ts   = n.ts;
                                p.flag = Flag::TEMP_LAGGING;
                            }
                            p.children.push_back(pid);
                        }
                    }
                }

                if (emit_ts > 0) {
                    const double e2e_us = static_cast<double>(now_ns() - emit_ts) / 1000.0;
                    e2e_latencies_us.push_back(e2e_us);
                }
                ++read_count;

                // Каждые 100 мс: Linear Sweep O(N) + прямой сброс полного JSON-дампа на диск
                const int64_t cur_ns = now_ns();
                if (cur_ns - last_ui_ns >= 100'000'000LL) {
                    ui_intervals_ms.push_back(static_cast<double>(cur_ns - last_ui_ns) / 1e6);
                    last_ui_ns = cur_ns;

                    for (auto& [id, nd] : graph) {
                        if (nd.flag == Flag::TEMP_LAGGING && (seq_ts - nd.ts) > 5000) {
                            nd.flag = Flag::Orphan;
                        }
                    }

                    std::string dump;
                    dump.reserve(graph.size() * 64);
                    dump += "{\"nodes\":[";
                    for (const auto& [id, nd] : graph) {
                        dump += "{\"id\":" + std::to_string(id) + ",\"bin\":\"" + nd.binary + "\"},";
                    }
                    dump += "]}";

                    // Наивная прямая перезапись файла без атомарного rename
                    std::ofstream fout(out_json, std::ios::binary | std::ios::trunc);
                    fout.write(dump.data(), static_cast<std::streamsize>(dump.size()));
                    total_ui_bytes += dump.size();
                }
            }

            if (got_any) {
                active_cpu_ns += static_cast<double>(now_ns() - cpu_t0);
            } else {
                if (producer_done.load(std::memory_order_acquire)) break;
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
        }

        producer.join();
        const double wall_ns = static_cast<double>(now_ns());

        
        return build_report("1. Naive Monolith (File I/O + DOM + Full Dump)",
                            e2e_latencies_us, ui_intervals_ms, active_cpu_ns, wall_ns, total_ui_bytes);
    }

private:
    static StreamReport build_report(const std::string& name,
                                     std::vector<double>& lat_us,
                                     const std::vector<double>& intervals_ms,
                                     double cpu_ns,
                                     double wall_ns,
                                     std::size_t bytes) {
        std::sort(lat_us.begin(), lat_us.end());
        double jitter_sum = 0.0;
        for (double iv : intervals_ms) {
            jitter_sum += std::abs(iv - 100.0);
        }

        StreamReport r{};
        r.engine_name   = name;
        r.e2e_p50_us    = lat_us.empty() ? 0.0 : lat_us[lat_us.size() / 2];
        r.e2e_p99_us    = lat_us.empty() ? 0.0 : lat_us[static_cast<std::size_t>(lat_us.size() * 0.99)];
        r.e2e_max_ms    = lat_us.empty() ? 0.0 : (lat_us.back() / 1000.0);
        r.cpu_usage_pct = (wall_ns > 0.0) ? (cpu_ns / wall_ns) * 100.0 : 0.0;
        r.ui_jitter_ms  = intervals_ms.empty() ? 0.0 : (jitter_sum / static_cast<double>(intervals_ms.size()));
        r.ui_traffic_kb = bytes / 1024;
        return r;
    }
};

// ============================================================================
// 2. ПОТОКОВЫЙ КОНВЕЙЕР R3E (3 воркера, SIMD, PMR, Bucket-Wheel, DeltaCache)
// ============================================================================


class R3EStreamEngine {
public:
    StreamReport run(const std::vector<std::string>& templates, int rate_ev_s, int duration_s) {
        // 1. Инициализируем директории tmpfs (/dev/shm на Linux или C:\dev\runtimecore\shm на Windows)
        init_io_paths();

        // Очищаем входной файл tetragon.log перед запуском потока
        const char* in_dir  = std::getenv("RR_IN_DIR");
        const char* in_file = std::getenv("RR_IN_FILE");
        const std::string log_file_path =
            std::string(in_dir ? in_dir : (
#ifdef _WIN32
                "C:\\dev\\runtimecore\\shm"
#else
                "/dev/shm/radar_in"
#endif
            )) + "/" + (in_file ? in_file : "tetragon.log");

        {
            std::ofstream trunc_out(log_file_path, std::ios::binary | std::ios::trunc);
        }

        // Чистый сброс PMR-арен перед запуском
        {
            std::unique_lock ul(g_pid_mtx);
            std::destroy_at(&g_pid_map);
            std::destroy_at(&g_exec_map);
            arena_lite.release();
            arena_fat.release();
            std::construct_at(&g_pid_map, 131072, std::hash<Pid>{}, std::equal_to<>{},
                              PMR<std::pair<const Pid, LiteInfo>>{ &arena_lite });
            std::construct_at(&g_exec_map, 131072, ExecHash{}, std::equal_to<>{},
                              PMR<std::pair<const ExecId, std::shared_ptr<FatInfo>>>{ &arena_fat });
        }

        g_wheel = StubWheel{};
        g_delta.clear();
        g_delta.set_period(100);

        const std::size_t total_events = static_cast<std::size_t>(rate_ev_s * duration_s);
        std::vector<double> e2e_latencies_us;
        std::vector<double> ui_intervals_ms;
        e2e_latencies_us.reserve(total_events);

        std::atomic<bool> producer_done{false};
        std::atomic<bool> ingest_done{false};

        const auto t_origin = Clock::now();
        auto now_ns = [&]() -> int64_t {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t_origin).count();
        };

        // ПРОДЬЮСЕР: дописывает 10 000 ev/s напрямую в файл tmpfs (эмуляция вывода Tetragon)
        std::thread producer([&]() {
            constexpr int batch_ms = 10;
            const std::size_t batch_size = static_cast<std::size_t>((rate_ev_s * batch_ms) / 1000);
            std::size_t sent = 0;

            std::ofstream stream_out(log_file_path, std::ios::binary | std::ios::app);

            while (sent < total_events) {
                const int64_t t_emit = now_ns();
                std::string chunk;
                chunk.reserve(batch_size * 2600);

                for (std::size_t b = 0; b < batch_size && sent < total_events; ++b, ++sent) {
                    chunk += inject_emit_ts(templates[sent % templates.size()], t_emit);
                    chunk += '\n';
                }

                stream_out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
                stream_out.flush();

                const double target_s = static_cast<double>(sent) / static_cast<double>(rate_ev_s);
                const double actual_s = static_cast<double>(now_ns()) / 1e9;
                if (target_s - actual_s > 0.0005) {
                    std::this_thread::sleep_for(std::chrono::duration<double>(target_s - actual_s));
                }
            }
            producer_done.store(true, std::memory_order_release);
        });

        // ФОНОВЫЙ ВОРКЕР UI: атомарная публикация дельт через write_to_tmpfs ("delta.json")
        std::atomic<std::size_t> total_ui_bytes{0};
        std::atomic<double> ui_cpu_ns{0.0};
        std::thread ui_worker([&]() {
            int64_t last_flush_ns = now_ns();
            std::string delta_out;
            double local_cpu = 0.0;

            while (!ingest_done.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                const int64_t cur_ns = now_ns();
                if (cur_ns - last_flush_ns >= 100'000'000LL) {
                    const int64_t c0 = now_ns();
                    ui_intervals_ms.push_back(static_cast<double>(cur_ns - last_flush_ns) / 1e6);
                    last_flush_ns = cur_ns;

                    if (g_delta.flush_if_needed(cur_ns / 1'000'000LL, delta_out)) {
                        write_to_tmpfs("delta.json", delta_out);
                        total_ui_bytes.fetch_add(delta_out.size(), std::memory_order_relaxed);
                    }
                    local_cpu += static_cast<double>(now_ns() - c0);
                }
            }
            ui_cpu_ns.store(local_cpu, std::memory_order_relaxed);
        });

        // ГОРЯЧИЙ КОНТУР R3E: чтение через read_raw() из tmpfs
        double hot_cpu_ns = 0.0;
        AuxState hot_aux;
        std::size_t read_count = 0;

        while (read_count < total_events) {
            std::string raw_line = read_raw();
            if (raw_line.empty()) {
                if (producer_done.load(std::memory_order_acquire)) {
                    // Даём 20 мс на дочитывание хвоста буфера ОС
                    std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    raw_line = read_raw();
                    if (raw_line.empty()) break;
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                    continue;
                }
            }

            const int64_t cpu_t0 = now_ns();
            const int64_t emit_ts = extract_emit_ts(raw_line);

            LiteInfo info{};
            if (jp::parse_lite(raw_line, info)) {
                const bool is_new = upsert_lite(info, g_pid_map);
                g_delta.register_event(make_event(info, is_new));

                for (const auto& [fn, rule_id] : DETECT_LITE) {
                    if (fn(info.pid, g_pid_map, g_exec_map, hot_aux)) {
                        apply_risk_flag(info.pid, rule_id, g_pid_map);
                    }
                }
                g_wheel.tick(now_ns() / 1'000'000LL, g_pid_map);
            }

            if (emit_ts > 0) {
                const double e2e_us = static_cast<double>(now_ns() - emit_ts) / 1000.0;
                e2e_latencies_us.push_back(e2e_us);
            }

            ++read_count;
            hot_cpu_ns += static_cast<double>(now_ns() - cpu_t0);
        }

        producer.join();
        ingest_done.store(true, std::memory_order_release);
        ui_worker.join();

        const double wall_ns      = static_cast<double>(now_ns());
        const double total_cpu_ns = hot_cpu_ns + ui_cpu_ns.load(std::memory_order_relaxed);

        std::sort(e2e_latencies_us.begin(), e2e_latencies_us.end());
        double jitter_sum = 0.0;
        for (double iv : ui_intervals_ms) {
            jitter_sum += std::abs(iv - 100.0);
        }

        StreamReport r{};
        r.engine_name   = "2. R3E Core (tmpfs I/O + SIMD + PMR + Delta)";
        r.e2e_p50_us    = e2e_latencies_us.empty() ? 0.0 : e2e_latencies_us[e2e_latencies_us.size() / 2];
        r.e2e_p99_us    = e2e_latencies_us.empty() ? 0.0 : e2e_latencies_us[static_cast<std::size_t>(e2e_latencies_us.size() * 0.99)];
        r.e2e_max_ms    = e2e_latencies_us.empty() ? 0.0 : (e2e_latencies_us.back() / 1000.0);
        r.cpu_usage_pct = (wall_ns > 0.0) ? (total_cpu_ns / wall_ns) * 100.0 : 0.0;
        r.ui_jitter_ms  = ui_intervals_ms.empty() ? 0.0 : (jitter_sum / static_cast<double>(ui_intervals_ms.size()));
        r.ui_traffic_kb = total_ui_bytes.load(std::memory_order_relaxed) / 1024;
        return r;
    }
};


// ============================================================================
// 3. ТОЧКА ВХОДА ПОТОКОВОГО СТЕНДА (#ifdef STREAM_BENCH)
// ============================================================================

#ifdef STREAM_BENCH
int main(int argc, char** argv) {
    const std::string log_path = (argc > 1) ? argv[1] : "tests/bench_100k.jsonl";
    const int rate_ev_s        = (argc > 2) ? std::stoi(argv[2]) : 10'000;
    const int duration_s       = (argc > 3) ? std::stoi(argv[3]) : 5; // 5 сек * 10k = 50 000 событий на движок

    std::ifstream file(log_path, std::ios::binary);
    if (!file) {
        std::cerr << "[ERROR] Не найден файл шаблонов: " << log_path << "\n";
        std::cerr << "Сначала сгенерируйте его: python tests/gen_tetragon_bench.py\n";
        return 1;
    }

    std::vector<std::string> templates;
    templates.reserve(50'000);
    std::string line;
    while (std::getline(file, line) && templates.size() < 50'000) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) templates.push_back(std::move(line));
    }
    if (templates.empty()) {
        std::cerr << "[ERROR] Файл шаблонов пуст!\n";
        return 1;
    }

    std::cout << "====================================================================================================\n";
    std::cout << " R3E STREAMING BENCHMARK (Open-Loop Load: " << rate_ev_s << " events/sec, " << duration_s << " sec)\n";
    std::cout << "====================================================================================================\n";

        std::cout << "Запуск теста 1/2 (R3E Core)..." << std::flush;
    const auto rep_r3e = R3EStreamEngine{}.run(templates, rate_ev_s, duration_s);
    std::cout << " готово.\n";

    std::cout << "Запуск теста 2/2 (Naive Monolith)..." << std::flush;
    const auto rep_naive = NaiveStreamEngine{}.run(templates, rate_ev_s, duration_s);
    std::cout << " готово.\n\n";


    std::cout << std::left << std::setw(44) << "Архитектура"
              << std::setw(14) << "E2E p50"
              << std::setw(14) << "E2E p99"
              << std::setw(14) << "Max фриз"
              << std::setw(12) << "CPU Load"
              << std::setw(14) << "UI Jitter"
              << "Трафик UI\n";
    std::cout << std::string(122, '-') << "\n";

    for (const auto& r : {rep_naive, rep_r3e}) {
        std::cout << std::left << std::setw(44) << r.engine_name
                  << std::setw(14) << (std::to_string(static_cast<int>(r.e2e_p50_us)) + " мкс")
                  << std::setw(14) << (std::to_string(static_cast<int>(r.e2e_p99_us)) + " мкс")
                  << std::setw(14) << (std::to_string(static_cast<int>(r.e2e_max_ms)) + " мс")
                  << std::setw(12) << (std::to_string(static_cast<int>(r.cpu_usage_pct)) + " %")
                  << std::setw(14) << (std::to_string(static_cast<int>(r.ui_jitter_ms)) + " мс")
                  << r.ui_traffic_kb << " КБ\n";
    }
    std::cout << "====================================================================================================\n";
    return 0;
}

#endif // STREAM_BENCH
