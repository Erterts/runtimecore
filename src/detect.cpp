#include "detect.hpp"
#include <array>
#include <shared_mutex>
#include "delta_cache.hpp"

extern std::shared_mutex g_pid_mtx;

void bfs_propagate_risk(Pid root, PidMap& lite)
{
    if (root == 0) return;

    constexpr std::size_t MAX_BFS_NODES = 1024;
    constexpr std::size_t BATCH_SIZE    = 64;

    std::array<Pid, MAX_BFS_NODES> q{};
    std::array<Event, BATCH_SIZE> local_events{};

    std::size_t head = 0;
    std::size_t tail = 0;
    std::size_t visited_total = 0;

    q[tail++] = root;

    while (head != tail)
    {
        std::size_t batch_count = 0;
        std::size_t ev_count    = 0;

        {
            // Держим read-lock сразу на пачку до 64 узлов — в 64 раза меньше contention на g_pid_mtx
            std::shared_lock rl(g_pid_mtx);

            while (head != tail && batch_count < BATCH_SIZE)
            {
                const Pid cur = q[head];
                head = (head + 1) & (MAX_BFS_NODES - 1);
                ++batch_count;

                if (++visited_total > config::RISK_PROP_LIMIT) {
                    head = tail; 
                    break;
                }

                auto it = lite.find(cur);
                if (it == lite.end()) continue;

                LiteInfo& info = it->second;
                const Flag old = info.flag.load(std::memory_order_relaxed);

                if (cur == root) {
                    if (old != Flag::Compromised) {
                        info.flag.store(Flag::Compromised, std::memory_order_relaxed);
                    }
                } else {
                    if (old == Flag::InRisk || old == Flag::Compromised) continue;

                    info.flag.store(Flag::InRisk, std::memory_order_relaxed);
                    local_events[ev_count++] = make_event(info, /*is_new=*/false);
                }

                std::size_t sibling_guard = 0;
                for (Pid child = info.first_child; child != 0; ) {
                    if (++sibling_guard > MAX_BFS_NODES) break;

                    auto cit = lite.find(child);
                    if (cit == lite.end()) break;

                    const Flag cflag = cit->second.flag.load(std::memory_order_relaxed);
                    if (child != root && cflag != Flag::InRisk && cflag != Flag::Compromised) {
                        const std::size_t next_tail = (tail + 1) & (MAX_BFS_NODES - 1);
                        if (next_tail == head) break;

                        q[tail] = child;
                        tail = next_tail;
                    }

                    child = cit->second.next_sibling;
                }
            }
        } // Отпускаем g_pid_mtx до регистрации дельт


        for (std::size_t i = 0; i < ev_count; ++i) {
            g_delta.register_event(local_events[i]);
        }
    }
}
