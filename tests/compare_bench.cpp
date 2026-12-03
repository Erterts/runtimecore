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

#include "globals.hpp"
#include "graph_struct.hpp"
#include "json_io.hpp"
#include "detect.hpp"
#include "detect_state.hpp"
#include "flag_change.hpp"
#include "delta_cache.hpp"

// TODO [STEP 0]: Подключить nlohmann/json в CMakeLists.txt
// #include <nlohmann/json.hpp>

std::shared_mutex g_pid_mtx;
StubWheel         g_wheel;
ExecIndex         g_exec_index;
DeltaCache        g_delta;

using Clock = std::chrono::high_resolution_clock;

struct RunReport {
    std::string config_name;
    double      total_time_ms{0.0};
    double      p50_ingest_ns{0.0};   // Задержка приёма события на горячем пути
    double      p99_ingest_ns{0.0};   // Хвостовая задержка (главный показатель реального времени)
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
        // TODO [POLICY 1]: Полный разбор строки через nlohmann::json::parse(raw, nullptr, false):
        // Извлечь сразу ВСЕ поля (pid, ppid, ts, container_hash, exec_id, binary, cwd, arguments, args)
        // в единую структуру, имитируя классический монолитный DOM-разбор.
        (void)raw;
        (void)out;
        return false;
    }
    bool parse_background(const std::string&) {
        return true; // В DOM всё уже распарсено на горячем пути
    }
};

// ============================================================================
// 2. ПОЛИТИКИ ХРАНЕНИЯ ГРАФА (StoragePolicy)
// ============================================================================

struct R3EPmrStorage {
    static constexpr const char* name = "PMR + Boost + Intrusive";
    void reset() { g_pid_map.clear(); }
    bool upsert(LiteInfo& pkt) { return upsert_lite(pkt, g_pid_map); }
};

struct StdHeapStorage {
    static constexpr const char* name = "std::unordered_map (Heap)";
    struct HeapNode {
        LiteInfo         info;
        std::string      binary;
        std::string      cwd;
        std::vector<Pid> children; // +24 Б и динамические аллокации на каждого ребёнка
    };
    std::unordered_map<Pid, HeapNode> map;

    void reset() { map.clear(); }
    bool upsert(LiteInfo& pkt) {
        // TODO [POLICY 2]: Реализовать вставку в std::unordered_map без PMR-арены
        // с созданием Stub-родителя (Flag::TEMP_LAGGING) и push_back в parent.children.
        (void)pkt;
        return false;
    }
};

// ============================================================================
// 3. ПОЛИТИКИ ТАЙМЕРА ПРОТУХАНИЯ STUB-УЗЛОВ (TimerPolicy)
// ============================================================================

struct R3EWheelTimer {
    static constexpr const char* name = "Bucket-Wheel O(1)";
    void reset() { g_wheel = StubWheel{}; }
    void tick(int64_t now_ms) { g_wheel.tick(now_ms, g_pid_map); }
};

struct LinearSweepTimer {
    static constexpr const char* name = "Linear Sweep O(N)";
    void reset() {}
    void tick(int64_t now_ms) {
        // TODO [POLICY 3]: Линейный обход всей хэш-таблицы (O(N)) для перевода
        // протухших Flag::TEMP_LAGGING узлов в Flag::Orphan.
        (void)now_ms;
    }
};

// ============================================================================
// 4. ПОЛИТИКИ ЭКСПОРТА НА ФРОНТЕНД (ExportPolicy)
// ============================================================================

struct R3EDeltaExport {
    static constexpr const char* name = "Incremental Delta (100ms)";
    void reset() { g_delta.clear(); g_delta.set_period(100); }
    void on_event(const LiteInfo& info, bool is_new) {
        g_delta.register_event(make_event(info, is_new));
    }
    std::size_t flush(int64_t now_ms) {
        std::string out;
        return g_delta.flush_if_needed(now_ms, out) ? out.size() : 0;
    }
};

struct FullGraphDumpExport {
    static constexpr const char* name = "Full State Dump (100ms)";
    void reset() {}
    void on_event(const LiteInfo&, bool) {}
    std::size_t flush(int64_t) {
        // TODO [POLICY 4]: Сериализовать весь текущий граф в JSON и вернуть размер строки.
        return 0;
    }
};

// ============================================================================
// 5. ПОЛИТИКИ ПОТОЧНОСТИ И ДЕТЕКТА (ExecutionPolicy: 1 Worker vs 3 Workers)
// ============================================================================

// Эталон R3E: 3 воркера + разделение на горячий DETECT_LITE (3 правила) и фоновый DETECT_DEEP (7 правил)
struct R3EMultiWorkerPipeline {
    static constexpr const char* name = "3 Workers + Split Detect (R3E)";

    template <typename Parser, typename Storage, typename Timer, typename Exporter>
    RunReport execute(const std::string& label, const std::vector<std::string>& raw_lines, double total_mb) {
        // TODO [POLICY 5A]: Запустить 3 параллельных потока:
        // - Поток 1 (Hot Ingest): parse_hot -> storage.upsert -> 3 лёгких правила (DETECT_LITE) -> timer.tick
        // - Поток 2 (Fat Parser): фоновый parse_background (jp::parse_full) в arena_fat
        // - Поток 3 (Deep Detect & Export): 7 тяжёлых правил (DETECT_DEEP) + exporter.flush каждые 100 мс
        // Замерить p50/p99 именно горячего потока приёма (Поток 1).
        (void)label; (void)raw_lines; (void)total_mb;
        return {};
    }
};

// Отключаем фичу #5: Всё в 1 потоке (парсинг + граф + все 10 правил детекта + экспорт)
struct SingleWorkerMonolith {
    static constexpr const char* name = "1 Worker Monolith (No Split)";

    template <typename Parser, typename Storage, typename Timer, typename Exporter>
    RunReport execute(const std::string& label, const std::vector<std::string>& raw_lines, double total_mb) {
        // TODO [POLICY 5B]: Выполнить весь цикл последовательно в одном потоке для каждого события:
        // parse_hot -> parse_background -> storage.upsert -> все 10 правил (DETECT_LITE + DETECT_DEEP)
        // -> timer.tick -> exporter.flush.
        // Ожидаемый эффект: резкий рост p99-задержки горячего пути из-за блокировки тяжёлыми правилами.
        (void)label; (void)raw_lines; (void)total_mb;
        return {};
    }
};

// ============================================================================
// 6. ТОЧКА ВХОДА СТЕНДА (#ifdef BENCH)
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

    // 0. Эталон R3E (все 5 архитектурных решений включены)
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport
    >("0. R3E Full (Все 5 решений)", raw_lines, total_mb));

    // 1. Отключаем только Two-Stage SIMD -> полный DOM nlohmann::json
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        NlohmannFullDomParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport
    >("1. Без SIMD (nlohmann Full DOM)", raw_lines, total_mb));

    // 2. Отключаем только PMR + Boost -> стандартная std::unordered_map в куче
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, StdHeapStorage, R3EWheelTimer, R3EDeltaExport
    >("2. Без PMR (std::unordered_map)", raw_lines, total_mb));

    // 3. Отключаем только Bucket-Wheel -> линейный проход Sweep O(N)
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, LinearSweepTimer, R3EDeltaExport
    >("3. Без Wheel (Linear Sweep)", raw_lines, total_mb));

    // 4. Отключаем только DeltaCache -> полный дамп графа каждые 100 мс
    reports.push_back(R3EMultiWorkerPipeline{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, FullGraphDumpExport
    >("4. Без DeltaCache (Full Dump)", raw_lines, total_mb));

    // 5. Отключаем только 3 воркера и разделение детекта -> 1 монолитный поток
    reports.push_back(SingleWorkerMonolith{}.execute<
        R3ETwoStageSimdParser, R3EPmrStorage, R3EWheelTimer, R3EDeltaExport
    >("5. Без 3 воркеров (1-Thread Monolith)", raw_lines, total_mb));

    // Вывод итоговой таблицы деградации
    std::cout << "====================================================================================================\n";
    std::cout << " ПОФАКТОРНЫЙ АНАЛИЗ (ABLATION STUDY) — Вклад каждого из 5 решений R3E\n";
std::cout << "====================================================================================================\n";
std::cout << std::left << std::setw(38) << "Конфигурация конвейера"
<< std::setw(14) << "Общее время"
<< std::setw(14) << "p50 приёма"
<< std::setw(14) << "p99 приёма"
<< std::setw(14) << "Скорость"
<< "Трафик UI\n";
std::cout << std::string(104, '-') << "\n";
for (const auto& r : reports) {
std::cout << std::left << std::setw(38) << r.config_name
<< std::setw(14) << (std::to_string(static_cast(r.total_time_ms)) + " мс")
<< std::setw(14) << (std::to_string(static_cast(r.p50_ingest_ns)) + " нс")
<< std::setw(14) << (std::to_string(static_cast(r.p99_ingest_ns)) + " нс")
<< std::setw(14) << (std::to_string(static_cast(r.throughput_mb_s)) + " МБ/с")
<< (r.output_bytes / 1024) << " КБ\n";
}
std::cout << "====================================================================================================\n";
return 0;
}
#endif // BENCH