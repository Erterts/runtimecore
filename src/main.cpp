#include <thread>
#include <csignal>
#include <stop_token>
#include <atomic>
#include <array>
#include <queue>
#include <semaphore>
#include <condition_variable>
#include <shared_mutex>
#include <chrono>
#include "globals.hpp"
#include "json_io.hpp"
#include "graph_struct.hpp"
#include "detect.hpp"
#include "delta_cache.hpp"
#include "snapshot.hpp"
#include "flag_change.hpp"
#include "detect_state.hpp"
#include "tmpfs.hpp"
#include "simdjson.h"
#include "history_ctrl.hpp"
// ─── shutdown ─────────────────────────────────────────
namespace {
    static_assert(std::atomic<bool>::is_always_lock_free, "atomic<bool> must be lock-free for signal handler");
    std::atomic<bool> g_os_running{true};

    void on_os_signal(int) noexcept {
        g_os_running.store(false, std::memory_order_relaxed);
    }

    void install_signal_handlers() noexcept {
        std::signal(SIGINT,  on_os_signal);
        std::signal(SIGTERM, on_os_signal);
    }
} 


// ─── Глобальные контейнеры ─────────────────────────────────────────
ExecIndex             g_exec_index;
static AuxState       g_aux;
DeltaCache            g_delta;
static SnapshotRing<> g_ring;
StubWheel             g_wheel;
HistoryController     g_history;

// ─── Мьютексы для карт (Reader / Writer) ───────────────────────────
std::shared_mutex        g_pid_mtx;
static std::shared_mutex g_exec_mtx;

// ─── Очередь 1: Main -> Heavy Worker (передача std::string raw) ───
struct FullJob { Pid pid; Pid ppid; ExecId exec_id; std::string raw; };
static std::mutex                  q_json_m;
static std::condition_variable_any q_json_cv;
static std::queue<FullJob>         q_json;

// ─── Очередь 2: Heavy Worker -> Detect Worker (Lock-Free SPSC) ─────
template <std::size_t Capacity>
class SpscPidRing {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of 2");
public:
    bool try_push(Pid pid) noexcept {
        const std::size_t h = head_.load(std::memory_order_relaxed);
        const std::size_t next = (h + 1) & (Capacity - 1);
        if (next == tail_.load(std::memory_order_acquire)) return false;
        buf_[h] = pid;
        head_.store(next, std::memory_order_release);
        return true;
    }

    bool try_pop(Pid& out) noexcept {
        const std::size_t t = tail_.load(std::memory_order_relaxed);
        if (t == head_.load(std::memory_order_acquire)) return false;
        out = buf_[t];
        tail_.store((t + 1) & (Capacity - 1), std::memory_order_release);
        return true;
    }

private:
    std::array<Pid, Capacity>            buf_{};
    alignas(64) std::atomic<std::size_t> head_{0}; // Изоляция кэш-линий (защита от False Sharing)
    alignas(64) std::atomic<std::size_t> tail_{0};
};

static SpscPidRing<4096>      q_det_ring;
static std::binary_semaphore  q_det_sem{0};

// ─── Worker 1: Heavy JSON → FatInfo → Lock-Free SPSC Detect ────────
void heavy_parser_worker(std::stop_token stoken)
{
    while (true)
    {
        FullJob job;
        {
            std::unique_lock lk(q_json_m);
            q_json_cv.wait(lk, stoken, [] { return !q_json.empty(); });
            if (q_json.empty()) break;

            job = std::move(q_json.front());
            q_json.pop();
        }

        auto [fat, ok] = jp::parse_full(job.raw);
        if (!ok) continue;

        {
            std::unique_lock wl(g_exec_mtx);
            if (!g_exec_index.insert(job.pid, job.exec_id)) continue;
            g_exec_map.emplace(job.exec_id, std::move(fat));
        }

        // Кладём PID в Lock-Free кольцо без блокировок и будим detect_worker семафором
        while (!q_det_ring.try_push(job.pid)) {
            if (stoken.stop_requested()) return;
            std::this_thread::yield();
        }
        q_det_sem.release();
    }
}

// ─── Worker 2: Deep-detect + батчевый BFS ──────────────────────────
void detect_worker(std::stop_token stoken)
{
    while (true)
    {
        Pid pid = 0;
        if (!q_det_ring.try_pop(pid)) {
            if (stoken.stop_requested()) break;
            q_det_sem.try_acquire_for(std::chrono::milliseconds(5));
            if (!q_det_ring.try_pop(pid)) continue;
        }

        bool alert = false;
        RuleId triggered_id{};
        {
            std::shared_lock rl(g_exec_mtx);
            for (auto [fn, id] : DETECT_DEEP) {
                if (fn(pid, g_pid_map, g_exec_map, g_aux)) {
                    alert = true;
                    triggered_id = id;
                    break;
                }
            }
        }

        if (!alert) continue;

        apply_risk_flag(pid, triggered_id, g_pid_map);
    }
}

// ─── Main-поток: Lite-парсинг, быстрые правила, сброс дельт ────────
#ifndef CATCH_CONFIG_MAIN
int main()
{
    init_io_paths();
    using clk = std::chrono::steady_clock;
    install_signal_handlers();

    // Порядок объявления важен: при выходе из main сначала остановится detect, затем heavy
    std::jthread heavy {heavy_parser_worker};
    std::jthread detect{detect_worker};

    int64_t next_tick = 0;

    while (g_os_running.load(std::memory_order_relaxed))
    {
        std::string raw = read_raw();
        if (!g_os_running.load(std::memory_order_relaxed)) break;

        if (!raw.empty()) {
            if (fast_json_validate(raw.data(), raw.size())) {
                LiteInfo lite;
                if (jp::parse_lite(raw, lite)) {
                    const bool inserted = upsert_lite(lite, g_pid_map);

                    {
                        std::shared_lock rl(g_exec_mtx);
                        for (auto [fn, id] : DETECT_LITE) {
                            if (fn(lite.pid, g_pid_map, g_exec_map, g_aux)) {
                                apply_risk_flag(lite.pid, id, g_pid_map);
                            }
                        }
                    }

                    {
                        std::lock_guard lg(q_json_m);
                        q_json.push({lite.pid, lite.ppid, lite.exec_id, std::move(raw)});
                    }
                    q_json_cv.notify_one();

                    g_delta.register_event(make_event(lite, inserted));
                }
            }
        } else {
#ifdef _WIN32
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
#endif
        }

        const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                                clk::now().time_since_epoch()).count();

        if (now >= next_tick) {
            std::unique_lock wl(g_pid_mtx);
            g_wheel.tick(now, g_pid_map);
            next_tick = now + BUCKET_STEP_MS;
        }

        const ControlAction act = g_history.poll();
        if (act == ControlAction::SwitchToHistory) {
            SnapshotGraph snap;
            if (g_ring.load_at(g_history.target_ts(), snap)) {
                std::string snap_json;
                je::to_snapshot(snap, g_history.target_ts(), snap_json);
                write_to_tmpfs("delta.json", snap_json);
            }
        } else if (act == ControlAction::SwitchToLive) {
            SnapshotGraph snap;
            if (!g_ring.load_latest(snap)) {
                std::shared_lock rl(g_pid_mtx);
                for (const auto& [pid, info] : g_pid_map) {
                    snap.emplace(pid, info);
                }
            }
            std::string live_json;
            je::to_snapshot(snap, now, live_json);
            write_to_tmpfs("delta.json", live_json);
            g_delta.clear();
        }

        if (!g_history.is_history_mode()) {
            std::string delta;
            if (g_delta.flush_if_needed(now, delta)) {
                write_to_tmpfs("delta.json", delta);
            }
        }

        {
            std::shared_lock rl(g_pid_mtx);
            g_ring.maybe_save(g_pid_map, now);
        }
    }

    // Кооперативная остановка: посылаем stop_token и будим воркеры для дочитывания хвоста
    heavy.request_stop();
    q_json_cv.notify_all();
    heavy.join();

    detect.request_stop();
    q_det_sem.release();
    detect.join();

    return 0;
}
#endif
