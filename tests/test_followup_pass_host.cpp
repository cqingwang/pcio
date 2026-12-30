// tests/test_followup_pass_host.cpp: which follow-ups share a prefill pass (DS41_FOLLOWUP_SHARED), and the record that
// lets the first follow-up of a batched chat continue. Host only.
#include "ds41_dual_glp.hpp"
#include "ds41_followup_pass.hpp"
#include "ds41_prefix_resume.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>

namespace fp = ds41::followup_pass;
namespace pr = ds41::prefix_resume;
using ds41::PrefillQueueItem;

static int g_checks = 0;
#define CHECK(c)                                                                  \
    do {                                                                          \
        ++g_checks;                                                               \
        if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); std::exit(1); } \
    } while (0)

constexpr int kChunk = 16384, kShort = 512;

struct Chat {
    uint64_t id;
    int total, left;
    bool follow_up = true;
    bool glp = false;
    uint32_t waits = 0;
};
using Groups = std::vector<ds41::PrefillBatchGroup>;
struct Step {
    std::vector<ds41::PrefillSlicePlan> plan;
    Groups groups;
};

// The planning of one engine step, in the order of 12_step_tp4.cuh.
Step plan_step(std::vector<Chat>& chats, bool on, int cap, ds41::PrefillFairness& fair, const ds41::PrefillOrder& order,
               int short_rows = kShort) {
    std::vector<PrefillQueueItem> q;
    std::map<uint64_t, Chat*> by;
    for (auto& c : chats) {
        by[c.id] = &c;
        if (c.left > 0) q.push_back({c.id, c.left, c.total, c.waits++, 0, c.id, {}});
    }
    const auto rows_of = [&](uint64_t id) {
        const Chat& c = *by.at(id);
        return fp::rows_to_share(c.follow_up, true, false, c.left, c.follow_up ? c.left : 0);
    };
    const auto same = [&](uint64_t a, uint64_t b) { return by.at(a)->glp == by.at(b)->glp; };
    Step s;
    s.plan = ds41::plan_interleaved_prefill(q, kChunk, short_rows, 16, &fair, order);
    if (on && !s.plan.empty()) {
        const uint64_t leader = s.plan[0].request_id;
        fp::add_chats(s.plan, q, kChunk, short_rows, fair, order, cap,
                      [&](uint64_t id) { return same(leader, id) ? rows_of(id) : 0; });
    }
    std::vector<uint8_t> solo, cls;
    ds41::dual_glp::partition_prefill_plan_by_glp(s.plan, [&](uint64_t id) noexcept { return by.at(id)->glp; }, cls);
    for (const auto& p : s.plan) {
        by.at(p.request_id)->waits = 0;
        solo.push_back(by.at(p.request_id)->follow_up);
    }
    s.groups = ds41::group_prefill_slices(s.plan, kChunk, true, cap, 512, &solo, true, &cls);
    if (on) fp::join_groups(s.groups, s.plan, cap, rows_of, same);
    for (const auto& g : s.groups) // the engine runs them all
        for (size_t k = 0; k < g.count; ++k) by.at(s.plan[g.start_idx + k].request_id)->left -= s.plan[g.start_idx + k].chunk_tokens;
    return s;
}

std::vector<int> rows_per_pass(std::vector<Chat> chats, bool on, int cap = 2048, int short_rows = kShort) {
    ds41::PrefillFairness fair;
    const auto order = ds41::PrefillOrder::from_env();
    std::vector<int> out;
    for (int n = 0; n < 64; ++n) {
        const Step s = plan_step(chats, on, cap, fair, order, short_rows);
        if (s.groups.empty()) break;
        for (const auto& g : s.groups) out.push_back(g.total_tokens);
    }
    return out;
}

void test_cases() {
    using V = std::vector<int>;
    auto four = [](int rows, int total = 15200) {
        std::vector<Chat> c;
        for (uint64_t i = 1; i <= 4; ++i) c.push_back({i, total, rows});
        return c;
    };
    CHECK((rows_per_pass(four(250), false) == V{250, 250, 250, 250})); // off: as before
    CHECK((rows_per_pass(four(250), true) == V{1000}));
    CHECK((rows_per_pass(four(256), true) == V{1024}));
    CHECK((rows_per_pass(four(300), true) == (fp::kMaxRows >= 1200 ? V{1200} : V{900, 300})));
    CHECK((rows_per_pass(four(900), true) == (fp::kMaxRows >= 1800 ? V{1800, 1800} : V{900, 900, 900, 900})));
    CHECK((rows_per_pass(four(1), true) == V{1, 1, 1, 1}));      // one row each: alone
    CHECK((rows_per_pass(four(300), true, 512) == V{300, 300, 300, 300})); // next to an answer on one node
    CHECK((rows_per_pass(four(200), true, 512) == V{400, 400}));
    CHECK((rows_per_pass(four(250, 1900), true, 2048, 2048) == V{1000}));  // short chats come as one plan
    CHECK((rows_per_pass(four(250, 1900), false, 2048, 2048) == V{250, 250, 250, 250}));
    auto six = four(100);
    six.push_back({5, 9000, 100});
    six.push_back({6, 9000, 100});
    CHECK((rows_per_pass(six, true) == V{600})); // up to kMaxChats (64) chats share one pass

    // 64 concurrent cached follow-ups: 64x32 packs into ONE 2,048-row pass; 64x64 into TWO passes (vs 64 serial off).
    {
        std::vector<Chat> c64_32, c64_64;
        for (uint64_t i = 1; i <= 64; ++i) {
            c64_32.push_back({i, 8192, 32});
            c64_64.push_back({i, 8192, 64});
        }
        CHECK((rows_per_pass(c64_32, true) == V{2048}));
        CHECK((rows_per_pass(c64_64, true) == V{2048, 2048}));
        CHECK(rows_per_pass(c64_32, false).size() == 64u);
    }

    auto cut = four(200);
    cut[1].follow_up = false; // a request that is no short continuation, third in the shortest-first order
    cut[1].left = 200;
    CHECK((rows_per_pass(cut, true) == V{200, 200, 400})); // 1 alone, 2 alone, then 3 and 4
    auto glp = four(200);
    glp[2].glp = glp[3].glp = true;
    CHECK((rows_per_pass(glp, true) == V{400, 400}));
    glp = four(200, 1900);
    glp[1].glp = true;
    CHECK((rows_per_pass(glp, true, 2048, 2048) == V{600, 200}));

    CHECK(fp::rows_to_share(true, true, false, 300, 300) == 300);
    CHECK(fp::rows_to_share(false, true, false, 300, 300) == 0);
    CHECK(fp::rows_to_share(true, false, false, 300, 300) == 0); // images
    CHECK(fp::rows_to_share(true, true, true, 300, 300) == 0);   // an internal request (DS41_PREFIX_SPLIT)
    CHECK(fp::rows_to_share(true, true, false, 300, 100) == 0);  // crosses a cold chunk boundary
    CHECK(fp::rows_to_share(true, true, false, 1, 1) == 0);
    unsetenv("DS41_FOLLOWUP_SHARED");
    CHECK(!fp::enabled_from_env());
    for (const char* v : {"0", "", "2", "on"}) { setenv("DS41_FOLLOWUP_SHARED", v, 1); CHECK(!fp::enabled_from_env()); }
    setenv("DS41_FOLLOWUP_SHARED", "1", 1);
    CHECK(fp::enabled_from_env());
    unsetenv("DS41_FOLLOWUP_SHARED");
    CHECK(fp::max_rows_from_env() == fp::kMaxRows);
    for (const char* v : {"", "0", "3", "-5", "x", "2048", "99999"}) { setenv("DS41_FOLLOWUP_SHARED_ROWS", v, 1); CHECK(fp::max_rows_from_env() == fp::kMaxRows); }
    for (int v : {4, 639, 640, 1023, 1024, 2047}) { setenv("DS41_FOLLOWUP_SHARED_ROWS", std::to_string(v).c_str(), 1); CHECK(fp::max_rows_from_env() == v); }
    unsetenv("DS41_FOLLOWUP_SHARED_ROWS");
    CHECK((rows_per_pass(four(250), true, 639) == V{500, 500})); // the limit of a test
    CHECK(fp::startup_tag(false) == 0u && fp::startup_tag(true) != 0u);
}

// Random queues, simulated to the end. With the switch nobody starts later (in passes) than without it, a follow-up is
// never cut, and the passes keep their limits.
void test_random() {
    std::mt19937 rng(11);
    int shared = 0;
    for (int round = 0; round < 3000; ++round) {
        std::vector<Chat> base;
        const int n = 1 + int(rng() % 8);
        for (int i = 0; i < n; ++i) {
            const bool f = rng() % 4 != 0;
            const int total = f ? 600 + int(rng() % 60000) : 1 + int(rng() % 40000);
            const int left = f ? 1 + int(rng() % std::min(1024, total - 1)) : total;
            base.push_back({uint64_t(i + 1), total, left, f, rng() % 5 == 0});
        }
        const int cap = rng() % 3 ? 2048 : 512;
        std::map<uint64_t, int> done[2];
        for (int on = 0; on < 2; ++on) {
            auto chats = base;
            ds41::PrefillFairness fair;
            const auto order = ds41::PrefillOrder::from_env();
            int passes = 0;
            for (int guard = 0; guard < 400; ++guard) {
                const Step s = plan_step(chats, on != 0, cap, fair, order);
                if (s.groups.empty()) break;
                size_t covered = 0;
                for (const auto& g : s.groups) {
                    ++passes;
                    CHECK(g.start_idx == covered);
                    covered += g.count;
                    int sum = 0;
                    bool follow = false, plain = false, stock = false, steered = false;
                    for (size_t k = 0; k < g.count; ++k) {
                        const auto& p = s.plan[g.start_idx + k];
                        const Chat& b = base[p.request_id - 1];
                        sum += p.chunk_tokens;
                        (b.follow_up ? follow : plain) = true;
                        (b.glp ? steered : stock) = true;
                        if (b.follow_up) CHECK(p.chunk_tokens == b.left); // one piece, as alone
                        done[on][p.request_id] = passes;
                    }
                    CHECK(sum == g.total_tokens);
                    CHECK(g.is_batched == (g.count > 1u));
                    if (g.count > 1u) {
                        CHECK(!(follow && plain) && !(stock && steered) && sum <= cap);
                        if (follow) { CHECK(on && sum <= fp::kMaxRows && g.count <= size_t(fp::kMaxChats)); ++shared; }
                    }
                }
                CHECK(covered == s.plan.size());
            }
            for (const auto& c : chats) CHECK(c.left == 0);
        }
        bool plain_wait = false; // new prompts take turns with the long queue, which moves them by a turn
        for (const auto& c : base) plain_wait |= !c.follow_up;
        if (!plain_wait) for (const auto& [id, at] : done[1]) CHECK(at <= done[0][id]);
    }
    CHECK(shared > 1000);
}

// A batch of new prompts leaves the record of its slices: the first follow-up behind each of them continues.
void test_record() {
    const auto th = pr::with_class_min({}, pr::class_min_override_from_env()); // as prefix_dispatch_thresholds()
    for (const int P : {600, 700, 1000}) {
        for (const bool pre_think : {false, true}) {
            const int hit = pre_think ? P - 1 : P, next = P + 300;
            pr::Provenance prov;
            const auto gate = [&] { return pr::checkpoint_gate(pre_think ? pr::kCkptPreThink : 0, hit, next, kChunk, prov, th, true); };
            CHECK(gate().verdict == pr::CkptGate::kProvenance); // today
            prov.observe_prefill_chunk(0, P, P, kChunk, th, /*small_prefill_class=*/true);
            const auto g = gate();
            CHECK(g.allowed() && g.micro && g.force_prefill_class && g.first_chunk == next - hit);
            // The shared pass records the continuation too, and the turn behind it continues as well.
            prov.adopt_checkpoint(hit);
            prov.observe_prefill_chunk(hit, next - hit, next, kChunk, th, true);
            CHECK(pr::checkpoint_gate(0, next, next + 200, kChunk, prov, th, true).allowed());
        }
    }
    CHECK(fp::kRecordRows <= fp::kMaxRows); // no record for batches that the GPU test has not cleared
}

int main() {
    test_cases();
    test_random();
    test_record();
    std::printf("test_followup_pass_host: PASS (%d checks)\n", g_checks);
    return 0;
}
