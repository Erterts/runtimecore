#define CATCH_CONFIG_MAIN
#include <catch2/catch.hpp>

#include <chrono>
#include <thread>
#include <string>
#include <shared_mutex>

#include "globals.hpp"
#include "flag_change.hpp"          // StubWheel
#include "detect.hpp"
#include "detect_state.hpp"
#include "snapshot.hpp"
#include "delta_cache.hpp"
#include "json_io.hpp"              // make_event()

/* ───────────────────────────────────────────────────────────
   Globals that normally live in src/main.cpp
   ─────────────────────────────────────────────────────────*/
std::shared_mutex g_pid_mtx;
StubWheel         g_wheel;
ExecIndex         g_exec_index;
DeltaCache        g_delta;

/* ───────────────────────────────────────────────────────────
   Helpers
   ─────────────────────────────────────────────────────────*/
static void reset_state()
{
    g_pid_map.clear();
    g_exec_map.clear();
    g_delta.clear();
    g_wheel          = StubWheel{};
    g_exec_index = ExecIndex{};
    g_delta.set_period(100);        // 100 ms for TC-11
}

/* =================================================================
   BLOCK A – Topology / OOO (TC-01 … TC-04)
   =================================================================*/
TEST_CASE("TC-01 [Topology] basic parent-child chain")
{
    reset_state();
    LiteInfo l1{}; l1.pid = 1;  l1.ppid = 0;  l1.ts = 100;
    LiteInfo l2{}; l2.pid = 10; l2.ppid = 1;  l2.ts = 101;
    LiteInfo l3{}; l3.pid = 20; l3.ppid = 10; l3.ts = 102;
    LiteInfo l4{}; l4.pid = 30; l4.ppid = 20; l4.ts = 103;
    REQUIRE(upsert_lite(l1, g_pid_map));
    REQUIRE(upsert_lite(l2, g_pid_map));
    REQUIRE(upsert_lite(l3, g_pid_map));
    REQUIRE(upsert_lite(l4, g_pid_map));

    const auto &n1 = g_pid_map.at(1);
    const auto &n2 = g_pid_map.at(10);
    const auto &n3 = g_pid_map.at(20);
    const auto &n4 = g_pid_map.at(30);

    CHECK(n2.ppid == 1);
    CHECK(n3.ppid == 10);
    CHECK(n4.ppid == 20);

    CHECK(n1.first_child == 10);
    CHECK(n2.first_child == 20);
    CHECK(n3.first_child == 30);
    CHECK(n4.first_child == 0);

    CHECK(n2.next_sibling == 0);
    CHECK(n3.next_sibling == 0);
    CHECK(n4.next_sibling == 0);

    CHECK(n1.flag.load() == Flag::Clean);
    CHECK(n2.flag.load() == Flag::Clean);
    CHECK(n3.flag.load() == Flag::Clean);
    CHECK(n4.flag.load() == Flag::Clean);
}

TEST_CASE("TC-02 [Out-of-Order] Stub-parent stitched later")
{
    reset_state();

    LiteInfo ch{}; ch.pid = 200; ch.ppid = 100; ch.ts = 1000;
    REQUIRE(upsert_lite(ch, g_pid_map));

    const auto &stub = g_pid_map.at(100);
    CHECK(stub.flag.load() == Flag::TEMP_LAGGING);
    CHECK(stub.first_child == 200);

    LiteInfo par{}; par.pid = 100; par.ppid = 1; par.ts = 1010;
    CHECK(upsert_lite(par, g_pid_map));

    const auto &parent = g_pid_map.at(100);
    CHECK(parent.flag.load() == Flag::Clean);
    CHECK(parent.first_child == 200);
    CHECK(g_pid_map.count(100) == 1);
}

TEST_CASE("TC-03 [Safety] self-loop & 2-node cycle do not hang")
{
    reset_state();
    LiteInfo s{}; s.pid = 50; s.ppid = 50; s.ts = 1;
    upsert_lite(s, g_pid_map);

    LiteInfo a{}; a.pid = 60; a.ppid = 61; a.ts = 2;
    LiteInfo b{}; b.pid = 61; b.ppid = 60; b.ts = 3;
    upsert_lite(a, g_pid_map);
    upsert_lite(b, g_pid_map);

    REQUIRE_NOTHROW(apply_risk_flag(50, RuleId::ReverseShell, g_pid_map));
    REQUIRE_NOTHROW(apply_risk_flag(60, RuleId::ReverseShell, g_pid_map));
}


TEST_CASE("TC-04 [Idempotency] duplicate insert is a no-op")
{
    reset_state();
    LiteInfo p{}; p.pid = 77; p.ppid = 1; p.ts = 100;
    REQUIRE(upsert_lite(p, g_pid_map));
    CHECK_FALSE(upsert_lite(p, g_pid_map));

    const auto &n1 = g_pid_map.at(1);
    CHECK(n1.first_child == 77);
    CHECK(g_pid_map.count(77) == 1);
}

/* =================================================================
   BLOCK B – StubWheel (TC-05 … TC-07)
   =================================================================*/
TEST_CASE("TC-05 [Wheel] exact boundary LAG→ORPHAN")
{
    reset_state();
    Pid pid = 100;
    LiteInfo st{}; st.pid = pid;
    st.flag.store(Flag::TEMP_LAGGING, std::memory_order_relaxed);
    g_pid_map.emplace(pid, st);
    int64_t t0 = 1000;
    g_wheel.tick(t0, g_pid_map);
    g_wheel.schedule(pid, t0);

    g_wheel.tick(t0 + 5080, g_pid_map);
    CHECK(g_pid_map.at(pid).flag.load() == Flag::TEMP_LAGGING);

    g_wheel.tick(t0 + 5120, g_pid_map);
    CHECK(g_pid_map.at(pid).flag.load() == Flag::Orphan);
}

TEST_CASE("TC-06 [Wheel] parent arrival cancels Orphan")
{
    reset_state();
    LiteInfo ch{}; ch.pid = 200; ch.ppid = 100; ch.ts = 1000;
    upsert_lite(ch, g_pid_map);

    LiteInfo par{}; par.pid = 100; par.ppid = 1; par.ts = 2000;
    upsert_lite(par, g_pid_map);

    g_wheel.tick(7000, g_pid_map);
    CHECK(g_pid_map.at(100).flag.load() == Flag::Clean);
}

TEST_CASE("TC-07 [Wheel] long jump converts all stubs")
{
    reset_state();
    for (Pid pid : {300, 301, 302})
    {
        LiteInfo st{}; st.pid = pid;
        st.flag.store(Flag::TEMP_LAGGING, std::memory_order_relaxed);
        g_pid_map.emplace(pid, st);
        g_wheel.schedule(pid, 1000);
    }
    g_wheel.tick(1000, g_pid_map);          // prime wheel
    g_wheel.tick(21000, g_pid_map);         // big leap

    for (Pid pid : {300, 301, 302})
        CHECK(g_pid_map.at(pid).flag.load() == Flag::Orphan);
}

/* =================================================================
   BLOCK C – Detection, BFS (TC-08 … TC-10)
   =================================================================*/
TEST_CASE("TC-08 [Detect] risk propagates to descendants")
{
    reset_state();
    LiteInfo n1{}; n1.pid = 1;  n1.ppid = 0;  n1.ts = 1;
    LiteInfo n2{}; n2.pid = 10; n2.ppid = 1;  n2.ts = 2;
    LiteInfo n3{}; n3.pid = 20; n3.ppid = 10; n3.ts = 3;
    LiteInfo n4{}; n4.pid = 30; n4.ppid = 20; n4.ts = 4;
    upsert_lite(n1, g_pid_map);
    upsert_lite(n2, g_pid_map);
    upsert_lite(n3, g_pid_map);
    upsert_lite(n4, g_pid_map);

    apply_risk_flag(10, RuleId::ReverseShell, g_pid_map);

    CHECK(g_pid_map.at(10).flag.load() == Flag::Compromised);
    CHECK(g_pid_map.at(20).flag.load() == Flag::InRisk);
    CHECK(g_pid_map.at(30).flag.load() == Flag::InRisk);
    CHECK(g_pid_map.at(1 ).flag.load() == Flag::Clean);
}

TEST_CASE("TC-09 [Detect] new child inherits InRisk")
{
    reset_state();
    LiteInfo par{}; par.pid = 10; par.ppid = 1; par.ts = 0;
    upsert_lite(par, g_pid_map);
    apply_risk_flag(10, RuleId::ReverseShell, g_pid_map);

    LiteInfo ch{}; ch.pid = 25; ch.ppid = 10; ch.ts = 10;
    upsert_lite(ch, g_pid_map);
    CHECK(g_pid_map.at(25).flag.load() == Flag::InRisk);
}

TEST_CASE("TC-10 [Detect] container-escape rule")
{
    reset_state();
    LiteInfo p{}; p.pid = 500; p.ppid = 0; p.ts = 0;  p.container_hash = 0x123456u;
    LiteInfo h{}; h.pid = 501; h.ppid = 500; h.ts = 1; h.container_hash = 0u;
    LiteInfo s{}; s.pid = 502; s.ppid = 500; s.ts = 2; s.container_hash = 0x123456u;
    upsert_lite(p, g_pid_map);
    upsert_lite(h, g_pid_map);
    upsert_lite(s, g_pid_map);

    AuxState dummy;
    CHECK( rule_container_escape(501, g_pid_map, g_exec_map, dummy) );
    CHECK_FALSE( rule_container_escape(502, g_pid_map, g_exec_map, dummy) );
}

/* =================================================================
   BLOCK D – DeltaCache & SnapshotRing (TC-11 … TC-12)
   =================================================================*/
TEST_CASE("TC-11 [DeltaCache] flush obeys 100 ms period")
{
    reset_state();
    std::string out;
    const int64_t t0 = 1000;
    g_delta.flush_if_needed(t0, out); 

    for (int i = 0; i < 3; ++i)
    {
        LiteInfo li{}; li.pid = i + 1; li.ppid = 0; li.ts = t0;
        g_delta.register_event(make_event(li, true));
    }

    CHECK_FALSE(g_delta.flush_if_needed(t0 + 50, out));   
    CHECK(      g_delta.flush_if_needed(t0 + 105, out));  
    CHECK_FALSE(out.empty());

    out.clear();
    CHECK_FALSE(g_delta.flush_if_needed(t0 + 110, out)); 
}



TEST_CASE("TC-12 [SnapshotRing] stores last 150 snapshots")
{
    reset_state();
    SnapshotRing<> ring;
    constexpr int64_t step_ms = 2000;

    for (int i = 1; i <= 200; ++i)
    {
        // tiny graph with single pid=i
        PidMap g;
        LiteInfo li{}; li.pid = i; li.ppid = 0; li.ts = i*step_ms;
        g.emplace(i, li);

        ring.maybe_save(g, i*step_ms);
    }

    SnapshotGraph snap;
    // snapshot #10 (ts = 20 000) should be evicted
    CHECK_FALSE(ring.load_at(10*step_ms, snap));

    // snapshot #51 is the oldest that must still exist
    CHECK( ring.load_at(51*step_ms, snap) );
     REQUIRE( snap.size() == 1 );
    REQUIRE( snap.count(51) == 1 );

    // newest snapshot must be #200
    CHECK( ring.load_at(200*step_ms, snap) );
    REQUIRE( snap.size() == 1 );
    REQUIRE( snap.count(200) == 1 );

    // load_latest() == snapshot #200
    CHECK( ring.load_latest(snap) );
    REQUIRE( snap.count(200) == 1 );
}