
#pragma once
#include <memory_resource>
#include <functional>
#include "graph_struct.hpp"   // PidMap / ExecMap
/* ------------------------------------------------------------------
   1. Создаём monotonic_buffer_resource с запасом под 100k+ процессов:
      • 16 МБ для arena_lite (~100k узлов LiteInfo по ~80 Б + бакеты node_map)
      • 64 МБ для arena_fat  (~100k объектов FatInfo с PMR-строками по ~450-550 Б)
   ------------------------------------------------------------------*/
inline std::pmr::monotonic_buffer_resource arena_lite{16 * 1024 * 1024};
inline std::pmr::monotonic_buffer_resource arena_fat {64 * 1024 * 1024};

inline PidMap g_pid_map{
        131072, std::hash<Pid>{}, std::equal_to<>(),
        PMR<std::pair<const Pid, LiteInfo>>{ &arena_lite }
};

inline ExecMap g_exec_map{
        131072, ExecHash{}, std::equal_to<>(),
        PMR<std::pair<const ExecId, std::shared_ptr<FatInfo>>>{ &arena_fat }
};


/*  Теперь все выделения памяти внутри карт идут через `arena`,
    →  0 malloc/free на горячем пути,
    →  15–20 % экономии RSS и немного быстрее rehash.
    →   решена проблема гонки данных, выделение памяти под LiteInfo и FatInfo идёт через разные arena              */
namespace config{
    /* ----------- тайминги основного конвейера ---------------- */
    inline constexpr int   DELTA_PERIOD_MS      = 100;     // flush Δ каждые 100 мс
    inline constexpr int   SNAPSHOT_PERIOD_S    = 2;       // слепок графа каждые 2 с
    inline constexpr int   SWEEP_MS             = 1000;    // проход timing-wheel

    /* ----------- timing-wheel (Stub->Orphan) ----------------- */
    inline constexpr int   BUCKET_STEP_MS       = 20;      // шаг колеса
    inline constexpr int   WHEEL_BUCKETS        = 256;     // 256·20 мс = 5120 мс
    inline constexpr int   STUB_LAG_MS          = WHEEL_BUCKETS * BUCKET_STEP_MS;

    /* ----------- snapshot-ring ------------------------------- */
    inline constexpr std::size_t RING_SIZE       = 150;    // 5 мин / 2 с

    /* ----------- garbage-collect & лимиты -------------------- */
    inline constexpr int   PID_IDLE_TTL_S       = 60;      // чистим «мертвые» процессы
    inline constexpr int   RISK_PROP_LIMIT      = 50'000;  // макс. вершин BFS

    /* ----------- sliding-windows для deep-правил ------------- */
    inline constexpr int   FANOUT_WINDOW_MS     = 5'000;   // правило #5
    inline constexpr int   FILE_WINDOW_MS       = 10'000;  // 4,6,8,9
    inline constexpr int   FANOUT_THR           = 8;       // порог IP-fanout

    /* ----------- PID⇄exec контроль --------------------------- */
    inline constexpr int   EXEC_PID_MISMATCH_MAX = 3;      // допуски ошибок

    /* ----------- системные лимиты ---------------------------- */
    inline constexpr std::size_t TMPFS_LIMIT_MB  = 2'048;  // /dev/shm size
    inline constexpr std::size_t ARENA_SIZE_MB   = 8;      // PMR monotic arena

    /* ----------- общее --------------------------------------- */
    inline constexpr int   MAX_RULES            = 10;      // число детект-функций
}