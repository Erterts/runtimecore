#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <unordered_map>
#include <queue>
#include <chrono>
#include <iomanip>
#include <algorithm>
#include <cstdint>
#include <shared_mutex>

// Подключаем реальные модули ядра R3E
#include "globals.hpp"
#include "graph_struct.hpp"
#include "json_io.hpp"
#include "detect.hpp"
#include "detect_state.hpp"
#include "flag_change.hpp"
#include "delta_cache.hpp"

// TODO [STEP 0]: Подключить библиотеку эталонного DOM-парсера (nlohmann/json) через CMake FetchContent
// #include <nlohmann/json.hpp>

// Глобальные объекты ядра R3E (при изолированной сборке стенда)
std::shared_mutex g_pid_mtx;
StubWheel         g_wheel;
ExecIndex         g_exec_index;
// Если g_delta уже определён в src/delta_cache.cpp, закомментируй строку ниже:
DeltaCache        g_delta;

using Clock = std::chrono::high_resolution_clock;

// ============================================================================
// БЛОК 1. СТРУКТУРЫ НАИВНОГО АНАЛОГА (Baseline: стандартная куча, без PMR и DOD)
// ============================================================================

struct NaiveNode {
    Pid              pid{0};
    Pid              ppid{0};
    int64_t          ts{0};
    uint64_t         container_hash{0};
    Flag             flag{Flag::Clean};
    std::string      exec_id;          // Обычная std::string в системной куче
    std::string      binary;           // Тяжёлые метаданные лежат прямо в узле графа
    std::string      cwd;
    std::vector<Pid> children;         // Отдельный динамический массив детей (+24 Б на узел)
};

using NaiveGraph = std::unordered_map<Pid, NaiveNode>;

struct StepMetrics {
    double   p50_ns{0.0};
    double   p99_ns{0.0};
    double   avg_ns{0.0};
    double   throughput_mb_s{0.0};
    uint64_t memory_or_traffic_bytes{0};
};

// Хелпер для замера распределения латентности (p50, p99, avg) по батчам или операциям
template <typename StepFn>
StepMetrics benchmark_distribution(std::size_t count, double total_mb, StepFn&& step_fn) {
    if (count == 0) return {};
    std::vector<double> samples;
    samples.reserve(count);

    const auto t_start = Clock::now();
    for (std::size_t i = 0; i < count; ++i) {
        const auto t0 = Clock::now();
        step_fn(i);
        const auto t1 = Clock::now();
        samples.push_back(std::chrono::duration<double, std::nano>(t1 - t0).count());
    }
    const auto t_end = Clock::now();

    const double total_ns = std::chrono::duration<double, std::nano>(t_end - t_start).count();
    std::sort(samples.begin(), samples.end());

    StepMetrics m{};
    m.avg_ns          = total_ns / static_cast<double>(count);
    m.p50_ns          = samples[count / 2];
    m.p99_ns          = samples[static_cast<std::size_t>(count * 0.99)];
    m.throughput_mb_s = (total_mb > 0.0) ? (total_mb / (total_ns / 1e9)) : 0.0;
    return m;
}

// ============================================================================
// БЛОК 2. ФУНКЦИИ-ЭТАЛОНЫ ДЛЯ АБЛЯЦИОННОГО СРАВНЕНИЯ (С TODO ДЛЯ РЕАЛИЗАЦИИ)
// ============================================================================

// 1. Парсинг: nlohmann::json (DOM в куче) против R3E Two-Stage simdjson
bool parse_naive_dom(const std::string& raw_json, NaiveNode& out_node) {
    // TODO [FUNC 1]: Реализовать разбор строки через nlohmann::json::parse(raw_json, nullptr, false).
    // Извлечь pid, ppid, time, exec_id, binary, cwd в поля NaiveNode.
    // Ожидаемый эффект: на 15-25x медленнее jp::parse_lite из-за аллокаций DOM-дерева.
    (void)raw_json;
    (void)out_node;
    return false;
}

// 2. Вставка и связывание графа: std::unordered_map + std::vector против PMR + node_map + intrusive list
bool upsert_naive_graph(const NaiveNode& pkt, NaiveGraph& graph) {
    // TODO [FUNC 2]: Реализовать вставку в std::unordered_map без PMR-арены:
    // - Найти/создать узел pkt.pid;
    // - При отсутствии родителя pkt.ppid создать Stub (Flag::TEMP_LAGGING);
    // - Добавить pkt.pid в вектор parent.children.push_back(pkt.pid) (динамическая аллокация!).
    (void)pkt;
    (void)graph;
    return false;
}

// 3. Очистка протухших Stub-узлов: Линейный Sweep O(N) против StubWheel O(1)
std::size_t sweep_naive_stubs(int64_t now_ms, NaiveGraph& graph) {
    // TODO [FUNC 3]: Реализовать классический линейный обход всей хэш-таблицы (for (auto& [pid, node] : graph)):
    // - Если node.flag == Flag::TEMP_LAGGING и (now_ms - node.ts >= config::STUB_LAG_MS),
    //   перевести в Flag::Orphan.
    // Ожидаемый эффект: резкие скачки p99-задержки при росте графа до 30k-100k узлов.
    (void)now_ms;
    (void)graph;
    return 0;
}

// 4. Распространение риска: Классический BFS с очередью std::queue и std::vector<Pid>
std::size_t bfs_naive_risk(Pid root, NaiveGraph& graph) {
    // TODO [FUNC 4]: Реализовать стандартный BFS через std::queue<Pid> и обход вектора node.children:
    // - Пометить root как Flag::Compromised, всех достижимых потомков как Flag::InRisk;
    // - Ограничить обход config::RISK_PROP_LIMIT и защититься от циклов.
    (void)root;
    (void)graph;
    return 0;
}

// 5. Сериализация состояния на фронтенд: Полный дамп графа против инкрементального DeltaCache
std::string export_naive_full_dump(const NaiveGraph& graph) {
    // TODO [FUNC 5]: Сформировать полный JSON-снимок всех узлов и рёбер текущего графа
    // (имитация классического REST/WebSocket поллинга без инкрементальных дельт).
    // Ожидаемый эффект: объём трафика в 100-200x больше, чем у DeltaCache.
    (void)graph;
    return "{}";
}

// ============================================================================
// БЛОК 3. ТОЧКА ВХОДА СТЕНДА (ОБЁРНУТА В #ifdef BENCH)
// ============================================================================

#ifdef BENCH
int main(int argc, char** argv) {
    const std::string log_path = (argc > 1) ? argv[1] : "logs/bench_100k.jsonl";

    // Шаг 0: Загружаем подготовленный лог Tetragon в ОЗУ
    std::ifstream file(log_path, std::ios::binary);
    if (!file) {
        std::cerr << "[ERROR] Не найден файл логов: " << log_path << "\n";
        std::cerr << "Сгенерируйте его командой: python tests/gen_tetragon_bench.py\n";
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

    const std::size_t N = raw_lines.size();
    const double total_mb = static_cast<double>(total_bytes) / (1024.0 * 1024.0);

    std::cout << "========================================================================================\n";
    std::cout << " R3E ABLATION STUDY BENCHMARK (Baseline Naive C++ vs R3E Data-Oriented Core)\n";
    std::cout << " Событий: " << N << " | Объём сырых логов: " << std::fixed << std::setprecision(2) << total_mb << " МБ\n";
    std::cout << "========================================================================================\n\n";

    // ------------------------------------------------------------------------
    // КОНВЕЙЕР А: BASELINE (Наивная архитектура)
    // ------------------------------------------------------------------------
    std::vector<NaiveNode> naive_events;
    naive_events.reserve(N);

    const auto m_naive_parse = benchmark_distribution(N, total_mb, [&](std::size_t i) {
        NaiveNode node{};
        if (parse_naive_dom(raw_lines[i], node)) {
            naive_events.push_back(std::move(node));
        }
    });

    NaiveGraph naive_graph;
    const auto m_naive_upsert = benchmark_distribution(naive_events.size(), 0.0, [&](std::size_t i) {
        upsert_naive_graph(naive_events[i], naive_graph);
    });

    constexpr std::size_t SWEEP_TICKS = 1000;
    int64_t naive_clock_ms = 1'000'000;
    const auto m_naive_sweep = benchmark_distribution(SWEEP_TICKS, 0.0, [&](std::size_t) {
        naive_clock_ms += 100; // Периодическая проверка каждые 100 мс
        sweep_naive_stubs(naive_clock_ms, naive_graph);
    });

    std::size_t naive_traffic_bytes = 0;
    for (std::size_t i = 0; i < naive_events.size(); i += 500) {
        naive_traffic_bytes += export_naive_full_dump(naive_graph).size();
    }

    // ------------------------------------------------------------------------
    // КОНВЕЙЕР Б: R3E CORE (Твоя оптимизированная архитектура)
    // ------------------------------------------------------------------------
    std::vector<LiteInfo> r3e_events;
    r3e_events.reserve(N);

    const auto m_r3e_parse = benchmark_distribution(N, total_mb, [&](std::size_t i) {
        LiteInfo info{};
        if (jp::parse_lite(raw_lines[i], info)) {
            r3e_events.push_back(info);
        }
    });

    g_pid_map.clear();
    g_delta.clear();
    const auto m_r3e_upsert = benchmark_distribution(r3e_events.size(), 0.0, [&](std::size_t i) {
        const bool is_new = upsert_lite(r3e_events[i], g_pid_map);
        g_delta.register_event(make_event(r3e_events[i], is_new));
    });

    int64_t r3e_clock_ms = r3e_events.empty() ? 1'000'000 : r3e_events.front().ts;
    const auto m_r3e_wheel = benchmark_distribution(SWEEP_TICKS, 0.0, [&](std::size_t) {
        r3e_clock_ms += 100; // Догоняющий тик 256-корзинного колеса (5 шагов по 20 мс)
        g_wheel.tick(r3e_clock_ms, g_pid_map);
    });

    std::size_t r3e_traffic_bytes = 0;
    std::string delta_buf;
    int64_t delta_clock_ms = 1'000'000;
    for (std::size_t i = 0; i < r3e_events.size(); i += 500) {
        delta_clock_ms += 100;
        if (g_delta.flush_if_needed(delta_clock_ms, delta_buf)) {
            r3e_traffic_bytes += delta_buf.size();
        }
    }

    // ------------------------------------------------------------------------
// СВОДНАЯ ТАБЛИЦА СРАВНЕНИЯ (p50 / p99 / Ускорение)
// ------------------------------------------------------------------------
auto print_row = [](const std::string& stage, const StepMetrics& base, const StepMetrics& opt) {
const double speedup_p99 = (opt.p99_ns > 0.0) ? (base.p99_ns / opt.p99_ns) : 0.0;
std::cout << std::left << std::setw(34) << stage
<< " | Base p50/p99: " << std::setw(8) << static_cast(base.p50_ns) << " / "
<< std::setw(10) << static_cast(base.p99_ns) << " нс"
<< " | R3E p50/p99: " << std::setw(7) << static_cast(opt.p50_ns) << " / "
<< std::setw(8) << static_cast(opt.p99_ns) << " нс"
<< " | Ускорение (p99): " << std::fixed << std::setprecision(1) << speedup_p99 << "x\n";
};
print_row("1. Парсинг JSON (DOM vs SIMD)",   m_naive_parse,  m_r3e_parse);
print_row("2. Вставка в граф (Heap vs PMR)",  m_naive_upsert, m_r3e_upsert);
print_row("3. Таймер Stub (Sweep vs Wheel)",  m_naive_sweep,  m_r3e_wheel);
std::cout << "\n4. Сравнение трафика на фронтенд: Full Dump = "
<< (naive_traffic_bytes / (1024 * 1024)) << " МБ vs R3E DeltaCache = "
<< (r3e_traffic_bytes / 1024) << " КБ\n";
std::cout << "========================================================================================\n";
return 0;
}
#endif // BENCH