#include "detect.hpp"
#include <array>
#include <shared_mutex>
#include "delta_cache.hpp"

extern std::shared_mutex g_pid_mtx;

/* -------------------------------------------------------------
   BFS-раскраска «Compromised -> InRisk» без динамических аллокаций
   Сложность O(|subtree|) за счёт интрузивного списка first_child/next_sibling.
   -------------------------------------------------------------*/
void bfs_propagate_risk(Pid root, PidMap& lite)
{
    if (root == 0) return;

    constexpr std::size_t MAX_BFS_NODES = 1024;
    std::array<Pid, MAX_BFS_NODES> q{};
    std::size_t head = 0;
    std::size_t tail = 0;
    std::size_t visited_total = 0;

    q[tail++] = root;

    while (head != tail)
    {
        const Pid cur = q[head];
        head = (head + 1) & (MAX_BFS_NODES - 1);

        // Жёсткий ограничитель числа шагов (страховка от любых аномалий графа)
        if (++visited_total > config::RISK_PROP_LIMIT) break;

        // Lock-per-step: держим read-lock доли микросекунды только на один узел
        std::shared_lock rl(g_pid_mtx);
        auto it = lite.find(cur);
        if (it == lite.end()) continue;

        LiteInfo& info = it->second;
        const Flag old = info.flag.load(std::memory_order_relaxed);

        if (cur == root) {
            if (old != Flag::Compromised) {
                info.flag.store(Flag::Compromised, std::memory_order_relaxed);
            }
        } else {
            // Если узел уже помечен — пропускаем повторный спуск (разрывает любые циклы в графе)
            if (old == Flag::InRisk || old == Flag::Compromised) continue;

            info.flag.store(Flag::InRisk, std::memory_order_relaxed);
            g_delta.register_event(make_event(info, /*is_new=*/false));
        }

        // Обход детей за O(|children|) с защитой от петли в списке next_sibling
        std::size_t sibling_guard = 0;
        for (Pid child = info.first_child; child != 0; ) {
            if (++sibling_guard > MAX_BFS_NODES) break;

            auto cit = lite.find(child);
            if (cit == lite.end()) break;

            const Flag cflag = cit->second.flag.load(std::memory_order_relaxed);
            // Не добавляем в очередь узлы, которые уже помечены (включая сам root)
            if (child != root && cflag != Flag::InRisk && cflag != Flag::Compromised) {
                const std::size_t next_tail = (tail + 1) & (MAX_BFS_NODES - 1);
                if (next_tail == head) break; // Защита от переполнения кольцевого буфера

                q[tail] = child;
                tail = next_tail;
            }

            child = cit->second.next_sibling;
        }
    }
}
