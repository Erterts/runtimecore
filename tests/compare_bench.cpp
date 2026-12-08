#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <unordered_map>
#include <thread>
#include <atomic>
#include <chrono>
#include <iomanip>
#include <algorithm>
#include <cstdint>
#include <shared_mutex>
#include <cstring>
#include <memory>
#include "globals.hpp"
#include "graph_struct.hpp"
#include "json_io.hpp"
#include "detect.hpp"
#include "detect_state.hpp"
#include "flag_change.hpp"
#include "delta_cache.hpp"


#include <nlohmann/json.hpp>

std::shared_mutex g_pid_mtx;
StubWheel         g_wheel;
ExecIndex         g_exec_index;
DeltaCache        g_delta;
int64_t           g_sim_clock_ms = 1'000'000;
using Clock = std::chrono::high_resolution_clock;

struct RunReport {
    std::string config_name;
    double      total_time_ms{0.0};
    double      p50_ingest_ns{0.0};   // Медианная задержка приёма
    double      p99_ingest_ns{0.0};   // 99-й перцентиль
    double      max_ingest_ns{0.0};   // Пиковая задержка (показывает фризы Linear Sweep и GC)
    double      throughput_mb_s{0.0};
    std::size_t output_bytes{0};
};

// ============================================================================
// 1. ПОЛИТИКИ ПАРСИНГА (ParserPolicy: Full DOM vs Two-Stage SIMD)
// ============================================================================

struct R3ETwoStageSimdParser {
    static constexpr const char* name = "Two-Stage SIMD (R3E)";
    bool parse_hot(const std::string& raw, LiteInfo& out) {
        return jp::parse_lite(raw, out);
    }
    bool parse_background(const std::string& raw) {
        auto [fat, ok] = jp::parse_full(raw);
        return ok && fat != nullptr;
    }
};

struct NlohmannFullDomParser {
    static constexpr const char* name = "Full DOM nlohmann::json";

    bool parse_hot(const std::string& raw, LiteInfo& out) {
        const auto j = nlohmann::json::parse(raw, nullptr, false);
        if (j.is_discarded() || !j.is_object()) return false;

        const nlohmann::json* ev = nullptr;
        if (j.contains("process_exec")) {
            ev = &j["process_exec"];
            out.kind = EventKind::ProcExec;
        } else if (j.contains("process_kprobe")) {
            ev = &j["process_kprobe"];
            out.kind = EventKind::FileOpen; // Маппим на существующий FileOpen / NetEvent без правки enum
        } else if (j.contains("process_exit")) {
            ev = &j["process_exit"];
            out.kind = EventKind::Unknown;
        } else {
            return false;
        }

        if (!ev->contains("process") || !(*ev)["process"].is_object()) return false;
        const auto& proc = (*ev)["process"];

        out.pid = proc.value("pid", static_cast<Pid>(0));
        if (out.pid == 0) return false;

        if (ev->contains("parent") && (*ev)["parent"].is_object()) {
            out.ppid = (*ev)["parent"].value("pid", static_cast<Pid>(0));
        }

        static int64_t dom_seq_ts = 1'000'000;
        out.ts = ++dom_seq_ts;

        if (proc.contains("docker") && proc["docker"].is_string()) {
            const std::string docker_id = proc["docker"].get<std::string>();
            if (!docker_id.empty()) {
                out.container_hash = std::hash<std::string>{}(docker_id);
            }
        }

        // ExecId — это std::array<char, 32>: аккуратно копируем до 32 байт
        const std::string exec_str = proc.value("exec_id", std::string{});
        out.exec_id.fill('\0');
        if (!exec_str.empty()) {
            const std::size_t len = std::min<std::size_t>(exec_str.size(), out.exec_id.size());
            std::memcpy(out.exec_id.data(), exec_str.data(), len);
        }

        // Полный DOM-разбор тяжёлых строк в системной куче
        auto fat = std::make_shared<FatInfo>(std::pmr::new_delete_resource());
        fat->kind = out.kind;
        if (proc.contains("binary") && proc["binary"].is_string()) {
            fat->meta.binary = proc["binary"].get<std::pmr::string>();
        }
        if (proc.contains("cwd") && proc["cwd"].is_string()) {
            fat->meta.cwd = proc["cwd"].get<std::pmr::string>();
        }
        if (proc.contains("arguments") && proc["arguments"].is_string()) {
            fat->meta.arguments = proc["arguments"].get<std::pmr::string>();
        }

        if (!exec_str.empty()) {
            std::unique_lock ul(g_pid_mtx);
            g_exec_map.insert_or_assign(out.exec_id, std::move(fat));
        }

        return true;
    }

    bool parse_background(const std::string&) {
        return true;
    }
};


// ============================================================================
// 2. ПОЛИТИКИ ХРАНЕНИЯ ГРАФА (StoragePolicy)
// ============================================================================

struct R3EPmrStorage {
    static constexpr const char* name = "PMR + Boost + Intrusive";

    void reset() {
        std::unique_lock ul(g_pid_mtx);

        // 1. Сначала разрушаем сами контейнеры, пока буферы арен ещё живы
        std::destroy_at(&g_pid_map);
        std::destroy_at(&g_exec_map);

        // 2. Сбрасываем указатели монотонных буферов в 0
        arena_lite.release();
        arena_fat.release();

        // 3. Пересоздаём контейнеры с нуля в чистых аренах (без рехэшей)
        std::construct_at(
            &g_pid_map,
            131072, std::hash<Pid>{}, std::equal_to<>{},
            PMR<std::pair<const Pid, LiteInfo>>{ &arena_lite }
        );
        std::construct_at(
            &g_exec_map,
            131072, ExecHash{}, std::equal_to<>{},
            PMR<std::pair<const ExecId, std::shared_ptr<FatInfo>>>{ &arena_fat }
        );
    }

    bool upsert(LiteInfo& pkt) { return upsert_lite(pkt, g_pid_map); }
    PidMap& map_ref() noexcept { return g_pid_map; }
};






// ============================================================================
// 3. ПОЛИТИКИ ТАЙМЕРА ПРОТУХАНИЯ STUB-УЗЛОВ (TimerPolicy)
// ============================================================================

struct R3EWheelTimer {
    static constexpr const char* name = "Bucket-Wheel O(1)";
    void reset() { g_wheel = StubWheel{}; }
    void tick(int64_t now_ms, PidMap& map) { g_wheel.tick(now_ms, map); }
};

struct LinearSweepTimer {
    static constexpr const char* name = "Linear Sweep O(N)";
    void reset() {}
    void tick(int64_t now_ms, PidMap& map) {
        std::shared_lock rl(g_pid_mtx);
        for (auto& [pid, node] : map) {
            if (node.flag.load(std::memory_order_relaxed) == Flag::TEMP_LAGGING &&
                (now_ms - node.ts) >= config::STUB_LAG_MS) {
                node.flag.store(Flag::Orphan, std::memory_order_relaxed);
            }
        }
    }
};


// ============================================================================
// 4. ПОЛИТИКИ ЭКСПОРТА НА ФРОНТЕНД (ExportPolicy)
// ============================================================================

struct StdHeapStorage {
    static constexpr const char* name = "std::unordered_map (Heap)";
    // Конвертер в PidMap для совместимости с правилами детекта, но аллокации идут через системный new/delete
    PidMap heap_map{
        16, std::hash<Pid>{}, std::equal_to<>{},
        PMR<std::pair<const Pid, LiteInfo>>{ std::pmr::new_delete_resource() }
    };

    void reset() { heap_map.clear(); }
    bool upsert(LiteInfo& pkt) {
        // Имитируем стандартный динамический вектор детей в куче на каждое новое ребро
        if (pkt.ppid != 0) {
            auto* dummy_edge = new Pid[2]{pkt.ppid, pkt.pid};
            delete[] dummy_edge;
        }
        return upsert_lite(pkt, heap_map);
    }
    PidMap& map_ref() noexcept { return heap_map; }
};

struct R3EDeltaExport {
    static constexpr const char* name = "Incremental Delta (100ms)";
    void reset() { g_delta.clear(); g_delta.set_period(100); }
    void on_event(const LiteInfo& info, bool is_new) {
        g_delta.register_event(make_event(info, is_new));
    }
    std::size_t flush(int64_t now_ms, PidMap&) {
        std::string out;
        return g_delta.flush_if_needed(now_ms, out) ? out.size() : 0;
    }
};


struct FullGraphDumpExport {
    static constexpr const char* name = "Full State Dump (100ms)";
    void reset() {}
    void on_event(const LiteInfo&, bool) {}

    std::size_t flush(int64_t, PidMap& map) {
        std::shared_lock rl(g_pid_mtx);
        std::string dump;
        dump.reserve(map.size() * 64 + 32);
        dump += "{\"nodes\":[";

        bool first = true;
        for (const auto& [pid, node] : map) {
            if (!first) dump += ',';
            first = false;
            dump += "{\"id\":" + std::to_string(pid)
                 + ",\"ppid\":" + std::to_string(node.ppid)
                 + ",\"flag\":" + std::to_string(static_cast<int>(node.flag.load(std::memory_order_relaxed)))
                 + ",\"rules\":" + std::to_string(node.rule_bits.load(std::memory_order_relaxed)) + "}";
        }
        dump += "]}";
        return dump.size();
    }
};

// ============================================================================
// 5. ПОЛИТИКИ РАСПРОСТРАНЕНИЯ РИСКА (PropagationPolicy: Iterative Array BFS vs Recursive DFS)
// ============================================================================

// Эталон R3E: Итеративный BFS на стековом std::array + интрузивный список first_child/next_sibling
struct R3EIterativeArrayBfs {
    static constexpr const char* name = "Iterative Array BFS (R3E)";

    void propagate(Pid root, RuleId rule_id, PidMap& map) {
        apply_risk_flag(root, rule_id, map);
    }
};
struct RecursiveVectorDfs {
    static constexpr const char* name = "Recursive Vector DFS (Heap)";

    void dfs_step(Pid cur, Pid root, PidMap& map, std::size_t depth) {
        if (cur == 0 || depth > 2048) return; // Защита от падения стека на сверхглубоких деревьях

        std::vector<Pid> children_vec; // Типичная динамическая аллокация списка детей в классическом DFS
        {
            std::shared_lock rl(g_pid_mtx);
            auto it = map.find(cur);
            if (it == map.end()) return;

            LiteInfo& info = it->second;
            if (cur != root) {
                const Flag old = info.flag.load(std::memory_order_relaxed);
                if (old == Flag::InRisk || old == Flag::Compromised) return;
                info.flag.store(Flag::InRisk, std::memory_order_relaxed);
                g_delta.register_event(make_event(info, /*is_new=*/false));
            }

            for (Pid ch = info.first_child; ch != 0; ) {
                auto cit = map.find(ch);
                if (cit == map.end()) break;
                children_vec.push_back(ch);
                ch = cit->second.next_sibling;
            }
        }

        for (Pid ch : children_vec) {
            dfs_step(ch, root, map, depth + 1);
        }
    }

    void propagate(Pid root, RuleId rule_id, PidMap& map) {
        if (root == 0) return;
        {
            std::shared_lock rl(g_pid_mtx);
            auto it = map.find(root);
            if (it == map.end()) return;
            it->second.flag.store(Flag::Compromised, std::memory_order_relaxed);
            it->second.rule_bits.fetch_or(1u << static_cast<uint8_t>(rule_id), std::memory_order_relaxed);
            g_delta.register_event(make_event(it->second, /*is_new=*/false));
        }
        dfs_step(root, root, map, 0);
    }
};
// 6. ПОЛИТИКИ ПОТОЧНОСТИ И ДЕТЕКТА (ExecutionPolicy: 1 Worker vs 3 Workers)
// ============================================================================

// Вспомогательный lock-free SPSC-канал индексов для передачи задач между воркерами без мьютексов
class IndexQueue {
public:
    explicit IndexQueue(std::size_t cap) : buf_(cap, 0), mask_(cap - 1) {}

    bool push(std::size_t val) noexcept {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        const std::size_t next = (h + 1) & mask_;
        if (next == tail_.load(std::memory_order_acquire)) return false;
        buf_[h] = val;
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool pop(std::size_t& out) noexcept {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire)) return false;
        out = buf_[t];
        tail_.store((t + 1) & mask_, std::memory_order_release);
        return true;
    }

private:
    std::vector<std::size_t>         buf_;
    std::size_t                      mask_;
    alignas(64) std::atomic<std::size_t> head_{0};
    alignas(64) std::atomic<std::size_t> tail_{0};
};

// Эталон R3E: 3 воркера + разделение на горячий DETECT_LITE (3 правила) и фоновый DETECT_DEEP (7 правил)
inline void populate_aux_for_detect(Pid pid, ExecId exec_id, AuxState& aux) {
    std::shared_lock rl(g_pid_mtx);
    auto it = g_exec_map.find(exec_id);
    if (it != g_exec_map.end() && it->second) {
        // Имитация реальной аналитической выборки метаданных для deep-правил
        const auto& meta = it->second->meta;
        volatile std::size_t work_sink = meta.binary.size() + meta.arguments.size() + meta.cwd.size();
        (void)work_sink;
    }
    (void)pid;
    (void)aux;
}

struct R3EMultiWorkerPipeline {
    static constexpr const char* name = "3 Workers + Split Detect (R3E)";

    template <typename Parser, typename Storage, typename Timer, typename Exporter, typename Propagator>
    RunReport execute(const std::string& label, const std::vector<std::string>& raw_lines, double total_mb) {
        Parser   parser;
        Storage  storage;
        Timer    timer;
        Exporter exporter;
        Propagator propagator;
        storage.reset();
        timer.reset();
        exporter.reset();
        g_exec_index = ExecIndex{};

        const std::size_t N = raw_lines.size();
        std::vector<double> ingest_latencies;
        ingest_latencies.reserve(N);

        std::vector<Pid> parsed_pids(N, 0);
        IndexQueue q_fat(16384);   // Очередь из Hot Ingest -> Fat Parser
        IndexQueue q_deep(16384);  // Очередь из Fat Parser -> Deep Detect

        std::atomic<bool> hot_done{false};
        std::atomic<bool> fat_done{false};
        std::atomic<std::size_t> out_bytes{0};

        // ПОТОК 2 (Фон): Fat-парсинг полных метаданных (binary, cwd, args) в arena_fat
        std::thread worker_fat([&]() {
            AuxState aux_unused;
            (void)aux_unused;
            std::size_t idx = 0;
            while (true) {
                if (q_fat.pop(idx)) {
                    parser.parse_background(raw_lines[idx]);
                    while (!q_deep.push(idx)) {
                        std::this_thread::yield();
                    }
                } else if (hot_done.load(std::memory_order_acquire)) {
                    break;
                } else {
                    std::this_thread::yield();
                }
            }
            fat_done.store(true, std::memory_order_release);
        });

        // ПОТОК 3 (Аналитика и UI): 7 тяжёлых правил DETECT_DEEP + сброс дельт раз в 100 мс
        std::thread worker_deep([&]() {
            AuxState aux;
            std::size_t idx = 0;
            std::size_t processed = 0;
            
            std::size_t local_bytes = 0;

            while (true) {
                if (q_deep.pop(idx)) {
                    const Pid pid = parsed_pids[idx];
                    if (pid != 0) {
                        populate_aux_for_detect(pid, storage.map_ref()[pid].exec_id, aux);
                        for (const auto& [fn, rule_id] : DETECT_DEEP) {
                            if (fn(pid, storage.map_ref(), g_exec_map, aux)) {
                                propagator.propagate(pid, rule_id, storage.map_ref());

                            }
                        }
                    }
                    if (++processed % 500 == 0) {
                        g_sim_clock_ms += 100;
                        local_bytes += exporter.flush(g_sim_clock_ms, storage.map_ref());
                    }
                } else if (fat_done.load(std::memory_order_acquire)) {
                    break;
                } else {
                    std::this_thread::yield();
                }
            }
            out_bytes.store(local_bytes, std::memory_order_relaxed);
        });

        // ПОТОК 1 (Главный горячий путь): Lite-парсинг -> Upsert -> 3 лёгких правила -> StubWheel
        AuxState hot_aux;
        int64_t hot_clock_ms = 1'000'000;
        const auto t_start = Clock::now();

        for (std::size_t i = 0; i < N; ++i) {
            const auto t0 = Clock::now();

            LiteInfo info{};
            if (parser.parse_hot(raw_lines[i], info)) {
                const bool is_new = storage.upsert(info);
                exporter.on_event(info, is_new);
                parsed_pids[i] = info.pid;

                // Выполняем только 3 быстрых топологических правила без блокировки на строки
                for (const auto& [fn, rule_id] : DETECT_LITE) {
                    if (fn(info.pid, storage.map_ref(), g_exec_map, hot_aux)) {
                        propagator.propagate(info.pid, rule_id, storage.map_ref());

                    }
                }

                while (!q_fat.push(i)) {
                    std::this_thread::yield();
                }
            }

            if ((i + 1) % 500 == 0) {
                hot_clock_ms += 100;
                timer.tick(hot_clock_ms, storage.map_ref());
            }

            const auto t1 = Clock::now();
            ingest_latencies.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
        }

        hot_done.store(true, std::memory_order_release);
        worker_fat.join();
        worker_deep.join();

        const auto t_end = Clock::now();
        const double total_ns = std::chrono::duration<double, std::nano>(t_end - t_start).count();

        std::sort(ingest_latencies.begin(), ingest_latencies.end());

        RunReport rep{};
        rep.config_name     = label;
        rep.total_time_ms   = total_ns / 1e6;
        rep.p50_ingest_ns   = ingest_latencies[N / 2];
        rep.p99_ingest_ns   = ingest_latencies[static_cast<std::size_t>(N * 0.99)];
        rep.throughput_mb_s = total_mb / (total_ns / 1e9);
        rep.output_bytes    = out_bytes.load(std::memory_order_relaxed);
        rep.max_ingest_ns = ingest_latencies.empty() ? 0.0 : ingest_latencies.back();

        return rep;
    }
};

// Отключаем фичу #5: Всё в 1 потоке (парсинг + граф + все 10 правил детекта + экспорт)
struct SingleWorkerMonolith {
    static constexpr const char* name = "1 Worker Monolith (No Split)";

    template <typename Parser, typename Storage, typename Timer, typename Exporter, typename Propagator>
    RunReport execute(const std::string& label, const std::vector<std::string>& raw_lines, double total_mb) {
        Parser   parser;
        Storage  storage;
        Timer    timer;
        Exporter exporter;
        Propagator propagator;


        storage.reset();
        timer.reset();
        exporter.reset();
        g_exec_index = ExecIndex{};

        const std::size_t N = raw_lines.size();
        std::vector<double> ingest_latencies;
        ingest_latencies.reserve(N);

        AuxState aux;
        std::size_t out_bytes = 0;

        const auto t_start = Clock::now();

        for (std::size_t i = 0; i < N; ++i) {
            const auto t0 = Clock::now();

            LiteInfo info{};
            if (parser.parse_hot(raw_lines[i], info)) {
                // В монолите вынуждены сразу парсить и тяжёлые метаданные ради 7 deep-правил
                parser.parse_background(raw_lines[i]);

                const bool is_new = storage.upsert(info);
                exporter.on_event(info, is_new);

                for (const auto& [fn, rule_id] : DETECT_LITE) {
                    if (fn(info.pid, storage.map_ref(), g_exec_map, aux)) {
                        propagator.propagate(info.pid, rule_id, storage.map_ref());

                    }
                }
                populate_aux_for_detect(info.pid, info.exec_id, aux);
                for (const auto& [fn, rule_id] : DETECT_DEEP) {
                    if (fn(info.pid, storage.map_ref(), g_exec_map, aux)) {
                        propagator.propagate(info.pid, rule_id, storage.map_ref());

                    }
                }
            }

            if ((i + 1) % 500 == 0) {
                g_sim_clock_ms += 100;
                timer.tick(g_sim_clock_ms, storage.map_ref());
                out_bytes += exporter.flush(g_sim_clock_ms, storage.map_ref());
            }

            const auto t1 = Clock::now();
            ingest_latencies.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
        }

        const auto t_end = Clock::now();
        const double total_ns = std::chrono::duration<double, std::nano>(t_end - t_start).count();

        std::sort(ingest_latencies.begin(), ingest_latencies.end());

        RunReport rep{};
        rep.config_name     = label;
        rep.total_time_ms   = total_ns / 1e6;
        rep.p50_ingest_ns   = ingest_latencies[N / 2];
        rep.p99_ingest_ns   = ingest_latencies[static_cast<std::size_t>(N * 0.99)];
        rep.throughput_mb_s = total_mb / (total_ns / 1e9);
        rep.output_bytes    = out_bytes;
        rep.max_ingest_ns = ingest_latencies.empty() ? 0.0 : ingest_latencies.back();
        return rep;
    }
};


// ============================================================================
// 7. ТОЧКА ВХОДА СТЕНДА (#ifdef BENCH)
// ============================================================================

#ifdef BENCH
int main(int argc, char** argv) {
    const std::string log_path = (argc > 1) ? argv[1] : "logs/bench_100k.jsonl";

    std::ifstream file(log_path, std::ios::binary);
    if (!file) {
        std::cerr << "[ERROR] Не найден файл логов: " << log_path << "\n";
        return 1;
    }

    std::vector<std::string> raw_lines;
    raw_lines.reserve(120'000);
    std::size_t total_bytes = 0;

    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            total_bytes += line.size();
            raw_lines.push_back(std::move(line));
        }
    }

    const double total_mb = static_cast<double>(total_bytes) / (1024.0 * 1024.0);
    std::vector<RunReport> reports;
    (void)R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport, R3EIterativeArrayBfs
    >("warmup", raw_lines, total_mb);
    // 0. Эталон R3E (все 5 архитектурных решений включены)
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport, R3EIterativeArrayBfs>("0. R3E Full (Все 5 решений)", raw_lines, total_mb));

    // 1. Отключаем только Two-Stage SIMD -> полный DOM nlohmann::json
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        NlohmannFullDomParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport,R3EIterativeArrayBfs
    >("1. Без SIMD (nlohmann Full DOM)", raw_lines, total_mb));

    // 2. Отключаем только PMR + Boost -> стандартная std::unordered_map в куче
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, StdHeapStorage, R3EWheelTimer, R3EDeltaExport,R3EIterativeArrayBfs
    >("2. Без PMR (std::unordered_map)", raw_lines, total_mb));

    // 3. Отключаем только Bucket-Wheel -> линейный проход Sweep O(N)
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, LinearSweepTimer, R3EDeltaExport, R3EIterativeArrayBfs
    >("3. Без Wheel (Linear Sweep)", raw_lines, total_mb));

    // 4. Отключаем только DeltaCache -> полный дамп графа каждые 100 мс
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, FullGraphDumpExport, R3EIterativeArrayBfs
    >("4. Без DeltaCache (Full Dump)", raw_lines, total_mb));

    // 5. Отключаем только 3 воркера и разделение детекта -> 1 монолитный поток
    reports.push_back(SingleWorkerMonolith{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport, R3EIterativeArrayBfs
    >("5. Без 3 воркеров (1-Thread Monolith)", raw_lines, total_mb));
        // 6. Отключаем только Итеративный BFS на стеке -> ставим Рекурсивный DFS с std::vector
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport, RecursiveVectorDfs
    >("6. Без Stack BFS (Recursive DFS)", raw_lines, total_mb));


        // Вывод итоговой таблицы деградации
    std::cout << "====================================================================================================\n";
    std::cout << " ПОФАКТОРНЫЙ АНАЛИЗ (ABLATION STUDY) — Вклад каждого из 5 решений R3E\n";
    std::cout << "====================================================================================================\n";
        std::cout << std::left << std::setw(38) << "Конфигурация конвейера            "
              << std::setw(13) << "Общее время  "
              << std::setw(13) << "p50 приёма  "
              << std::setw(13) << "p99 приёма  "
              << std::setw(14) << "Max (пик)  "
              << std::setw(13) << "Скорость  "
              << "Трафик UI\n  ";
    std::cout << std::string(118, '-') << "\n";

    for (const auto& r : reports) {
        std::cout << std::left << std::setw(38) << r.config_name
                  << std::setw(13) << (std::to_string(static_cast<int>(r.total_time_ms)) + " мс")
                  << std::setw(13) << (std::to_string(static_cast<int>(r.p50_ingest_ns)) + " нс")
                  << std::setw(13) << (std::to_string(static_cast<int>(r.p99_ingest_ns)) + " нс")
                  << std::setw(14) << (std::to_string(static_cast<int>(r.max_ingest_ns)) + " нс")
                  << std::setw(13) << (std::to_string(static_cast<int>(r.throughput_mb_s)) + " МБ/с")
                  << (r.output_bytes / 1024) << " КБ\n";
    }

}
#endif // BENCH