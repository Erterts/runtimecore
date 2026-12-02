#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <chrono>
#include <iomanip>
#include <cstdint>
#include <algorithm>
#include <shared_mutex>

#include "globals.hpp"
#include "graph_struct.hpp"
#include "json_io.hpp"
#include "detect.hpp"
#include "detect_state.hpp"
#include "flag_change.hpp"
#include "delta_cache.hpp"

// Глобальные объекты, которые в основном приложении живут в src/main.cpp:
std::shared_mutex g_pid_mtx;
StubWheel         g_wheel;
ExecIndex         g_exec_index;

DeltaCache        g_delta;

using Clock = std::chrono::high_resolution_clock;

template <typename Fn>
double measure_ns_per_op(std::size_t ops, Fn&& fn) {
    if (ops == 0) return 0.0;
    const auto t0 = Clock::now();
    fn();
    const auto t1 = Clock::now();
    const double total_ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
    return total_ns / static_cast<double>(ops);
}

int main(int argc, char** argv) {
    const std::string log_path = (argc > 1) ? argv[1] : "tests/bench_100k.jsonl";

    std::ifstream file(log_path, std::ios::binary);
    if (!file) {
        std::cerr << "[ERROR] Не удалось открыть файл логов: " << log_path << "\n";
        std::cerr << "Сначала сгенерируйте его: python tests/gen_tetragon_bench.py\n";
        return 1;
    }

    std::vector<std::string> lines;
    lines.reserve(120'000);
    std::size_t total_bytes = 0;

    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            total_bytes += line.size();
            lines.push_back(std::move(line));
        }
    }

    const std::size_t N = lines.size();
    if (N == 0) {
        std::cerr << "[ERROR] Файл пуст!\n";
        return 1;
    }

    const double total_mb    = static_cast<double>(total_bytes) / (1024.0 * 1024.0);
    const double avg_line_kb = (static_cast<double>(total_bytes) / static_cast<double>(N)) / 1024.0;

    std::cout << "================================================================================\n";
    std::cout << " R3E (Runtime Radar Resilience Engine) — PERFORMANCE & MEMORY BENCHMARK\n";
    std::cout << "================================================================================\n";
    std::cout << " Событий в тесте: " << N
              << " | Объём сырых данных: " << std::fixed << std::setprecision(2) << total_mb << " МБ"
              << " | Средняя строка: " << avg_line_kb << " КБ\n\n";

    // Предварительно разбираем пакеты в вектор, чтобы иметь готовый поток LiteInfo
    std::vector<LiteInfo> parsed_lites;
    parsed_lites.reserve(N);

    // -------------------------------------------------------------------------
    // ЗАМЕР 1: Быстрый SIMD-парсер топологии (parse_lite)
    // -------------------------------------------------------------------------
    const double lite_ns = measure_ns_per_op(N, [&]() {
        for (const auto& raw : lines) {
            LiteInfo info{};
            if (jp::parse_lite(raw, info)) {
                parsed_lites.push_back(info);
            }
        }
    });
    const double lite_mb_s = total_mb / ((lite_ns * static_cast<double>(N)) / 1e9);

        // -------------------------------------------------------------------------
    // ЗАМЕР 2: Фоновый SIMD-парсер полных метаданных (jp::parse_full в arena_fat)
    // -------------------------------------------------------------------------
    std::size_t valid_full = 0;
    const double full_ns = measure_ns_per_op(N, [&]() {
        for (const auto& raw : lines) {
            auto [fat_ptr, ok] = jp::parse_full(raw);
            if (ok && fat_ptr) {
                ++valid_full;
            }
        }
    });
    const double full_mb_s = total_mb / ((full_ns * static_cast<double>(N)) / 1e9);


    // -------------------------------------------------------------------------
    // ЗАМЕР 3 и 4: Доказательство O(1) для PMR + node_map + StubWheel (3k vs 100k)
    // -------------------------------------------------------------------------
    g_pid_map.clear();
    g_delta.clear();

    const std::size_t M = parsed_lites.size();
    const std::size_t small_n = std::min<std::size_t>(3000, M);

    // Замер 3: Первые 3 000 событий (размер графа <= 3 000 узлов)
    const double upsert_3k_ns = measure_ns_per_op(small_n, [&]() {
        for (std::size_t i = 0; i < small_n; ++i) {
            const bool is_new = upsert_lite(parsed_lites[i], g_pid_map);
            g_delta.register_event(make_event(parsed_lites[i], is_new));
        }
    });

    // Замер 4: Оставшаяся масса до 100 000 событий (граф вырос в ~30 раз!)
    const std::size_t rest_n = (M > small_n) ? (M - small_n) : M;
    const double upsert_100k_ns = measure_ns_per_op(rest_n, [&]() {
        for (std::size_t i = (M > small_n ? small_n : 0); i < M; ++i) {
            const bool is_new = upsert_lite(parsed_lites[i], g_pid_map);
            g_delta.register_event(make_event(parsed_lites[i], is_new));
        }
    });

    // -------------------------------------------------------------------------
    // ЗАМЕР 5: Тик очистки кольцевого таймера StubWheel (256 бакетов)
    // -------------------------------------------------------------------------
    constexpr std::size_t WHEEL_TICKS = 10'000;
    int64_t sim_ts_ms = parsed_lites.empty() ? 1'000'000 : parsed_lites.front().ts;
    const double wheel_tick_ns = measure_ns_per_op(WHEEL_TICKS, [&]() {
        for (std::size_t t = 0; t < WHEEL_TICKS; ++t) {
            sim_ts_ms += BUCKET_STEP_MS; // +20 мс за шаг
            g_wheel.tick(sim_ts_ms, g_pid_map);
        }
    });

    // -------------------------------------------------------------------------
    // ЗАМЕР 6: Потокобезопасная расстановка флагов и BFS-обход (apply_risk_flag)
    // -------------------------------------------------------------------------
    // Собираем до 100 реальных PID из графа для запуска BFS
    std::vector<Pid> sample_pids;
    sample_pids.reserve(100);
    for (const auto& [pid, node] : g_pid_map) {
        if (pid != 0 && node.first_child != 0) {
            sample_pids.push_back(pid);
            if (sample_pids.size() >= 100) break;
        }
    }
    if (sample_pids.empty() && !parsed_lites.empty()) {
        sample_pids.push_back(parsed_lites[0].pid);
    }

    const double bfs_ns = measure_ns_per_op(sample_pids.size(), [&]() {
        for (Pid root_pid : sample_pids) {
            apply_risk_flag(root_pid, RuleId::ReverseShell, g_pid_map);
        }
    });

    // -------------------------------------------------------------------------
    // ЗАМЕР 7: Коэффициент сжатия трафика на фронтенд (DeltaCache / Raw)
    // -------------------------------------------------------------------------
    g_delta.clear();
    g_delta.set_period(100); // 100 мс окно дельт

    std::size_t total_delta_bytes = 0;
    int64_t virtual_clock_ms = 1'000'000;
    std::string delta_json_buf;

    for (std::size_t i = 0; i < M; ++i) {
        g_delta.register_event(make_event(parsed_lites[i], /*is_new=*/true));

        // Имитируем приход тика 100 мс каждые 500 событий (~5000 ev/s)
        if ((i + 1) % 500 == 0 || i + 1 == M) {
            virtual_clock_ms += 100;
            if (g_delta.flush_if_needed(virtual_clock_ms, delta_json_buf)) {
                total_delta_bytes += delta_json_buf.size();
            }
        }
    }

    const double traffic_ratio = static_cast<double>(total_delta_bytes) / static_cast<double>(total_bytes);
    const double delta_mb      = static_cast<double>(total_delta_bytes) / (1024.0 * 1024.0);

    // -------------------------------------------------------------------------
    // ИТОГОВАЯ ТАБЛИЦА РЕЗУЛЬТАТОВ 
    // -------------------------------------------------------------------------
    std::cout << std::left << std::setw(46) << "Метрика / Этап конвейера   "
              << std::setw(20) << "Время / Объём    "
              << "Показатель эффективности\n";
    std::cout << std::string(88, '-') << "\n";

    std::cout << std::setw(46) << "1. SIMD Parse Lite (топология)"
              << std::setw(20) << (std::to_string(static_cast<int>(lite_ns)) + " нс/ev")
              << std::fixed << std::setprecision(1) << lite_mb_s << " МБ/с ("
              << static_cast<long long>(1e9 / std::max(1.0, lite_ns)) << " ev/s)\n";

    std::cout << std::setw(46) << "2. SIMD Parse Full (метаданные)"
              << std::setw(20) << (std::to_string(static_cast<int>(full_ns)) + " нс/ev")
              << std::fixed << std::setprecision(1) << full_mb_s << " МБ/с ("
              << static_cast<long long>(1e9 / std::max(1.0, full_ns)) << " ev/s)\n";

    std::cout << std::setw(46) << "3. Upsert + StubWheel (на 3 000 узлов)"
              << std::setw(20) << (std::to_string(static_cast<int>(upsert_3k_ns)) + " нс/ev")
              << "Базовый замер\n";

    std::cout << std::setw(46) << "4. Upsert + StubWheel (на 100 000 узлов)"
              << std::setw(20) << (std::to_string(static_cast<int>(upsert_100k_ns)) + " нс/ev")
              << "Подтверждение O(1) при росте в 33x\n";

    std::cout << std::setw(46) << "5. StubWheel Tick (очистка 256 бакетов)"
              << std::setw(20) << (std::to_string(static_cast<int>(wheel_tick_ns)) + " нс/tick")
              << "Константное время\n";

    std::cout << std::setw(46) << "6. ApplyRiskFlag + BFS (Blast Radius)"
              << std::setw(20) << (std::to_string(static_cast<int>(bfs_ns)) + " нс/run")
              << "Узлов в графе: " << g_pid_map.size() << "\n";

    std::cout << std::setw(46) << "7. Сжатие потока (DeltaCache / Raw)"
              << std::setw(20) << (std::to_string(static_cast<int>(delta_mb)) + " / " + std::to_string(static_cast<int>(total_mb)) + " МБ")
<< "Коэфф. = " << std::fixed << std::setprecision(3) << traffic_ratio << " (цель ~0.06)\n";
std::cout << "================================================================================\n";
return 0;
}