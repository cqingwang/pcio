// Host tests of include/ds41_edit_copy.hpp: what the edit cursor learns, when it says nothing, and that no input breaks it.
#include "../include/ds41_edit_copy.hpp"
#include "../include/ds41_fast.h"
#include "edit_copy_toy.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <random>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <unistd.h>

static long g_room = -1; // so many more allocations succeed; negative: all
static bool g_ran_out = false;
void* operator new(std::size_t n) {
    if (g_room == 0) { g_ran_out = true; throw std::bad_alloc(); }
    if (g_room > 0) --g_room;
    if (void* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

using ds41::edit_copy::Draft;
using ds41::edit_copy::EditCopy;

static int g_fail = 0;
#define CHECK(c, ...) do { if (!(c)) { ++g_fail; std::printf("FAIL %s:%d %s: ", __FILE__, __LINE__, #c); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

struct Walk { int tokens = 0, steps = 0, wrong = 0; double covered() const { return tokens ? 1.0 - double(steps) / tokens : 0; } };
// Writes `answer` step by step with drafts of the cursor, counted from byte `from`.
static Walk walk(Toy& toy, const std::string& prompt, const std::string& answer, size_t from, int cap = 15) {
    EditCopy e(tokenizer(toy));
    for (const int32_t t : toy.encode(prompt)) e.append(t);
    e.begin_answer();
    e.append(0);
    const auto ids = toy.encode(answer);
    Walk w; size_t at = 0;
    for (size_t i = 0; i < ids.size();) {
        const Draft d = e.propose(cap), again = e.propose(cap);
        CHECK(d.n == again.n && std::equal(d.token, d.token + d.n, again.token), "a draft must not change the state");
        size_t a = 0;
        while (a < static_cast<size_t>(d.n) && i + a < ids.size() && d.token[a] == ids[i + a]) ++a;
        const size_t take = std::min(a + 1, ids.size() - i);
        if (at >= from) { w.tokens += static_cast<int>(take); ++w.steps; w.wrong += d.n - static_cast<int>(a); }
        for (size_t j = 0; j < take; ++j, ++i) { at += toy.tok[static_cast<size_t>(ids[i])].size(); e.append(ids[i]); }
    }
    return w;
}

static const char* kNames[] = {"Aldona", "Bernard", "Celina", "Dorian", "Edyta", "Feliks", "Grazyna", "Hubert", "Irena", "Jakub"};
static const char* kTowns[] = {"Gdynia", "Opole", "Krosno", "Zamosc", "Leszno", "Elblag", "Tarnow", "Kielce", "Radom", "Sopot"};

// CSV in, JSON with other names of the keys and another order out. `behind`: other tables with the same values in front.
static void test_records(int behind) {
    std::string p, a = "[\n";
    for (int i = 0; i < behind; ++i) p += std::string(kTowns[i * 7 % 10]) + ";" + std::to_string(i * 13 % 997) + ";" + kNames[i * 3 % 10] + "\n";
    p += "id,name,town,sum\n";
    for (int i = 0; i < 10; ++i) {
        p += std::to_string(4100 + i * 37) + "," + kNames[i] + "," + kTowns[i] + "," + std::to_string(17 * i + 230) + "\n";
        a += "  {\n    \"town\": \"" + std::string(kTowns[i]) + "\",\n    \"customer\": \"" + kNames[i] + "\",\n    \"number\": " + std::to_string(4100 + i * 37) +
             ",\n    \"total\": " + std::to_string(17 * i + 230) + "\n  }" + (i < 9 ? ",\n" : "\n]\n");
    }
    Toy toy; size_t third = 0;
    for (int i = 0; i < 3; ++i) third = a.find("  {\n", third + 1);
    const Walk w = walk(toy, p, a, third);
    CHECK(w.covered() > 0.85, "records behind %d lines: covered %.2f, %d tokens in %d steps", behind, w.covered(), w.tokens, w.steps);
    CHECK(w.wrong * 20 < w.tokens, "records: %d wrong of %d", w.wrong, w.tokens);
}
static void test_numbered_lines() {
    std::string p, a;
    for (int i = 0; i < 9; ++i) { const std::string l = std::string(kNames[i]) + " went to " + kTowns[9 - i] + " and came back with " + kNames[(i + 3) % 10] + ".\n"; p += l; a += std::to_string(i + 1) + ". " + l; }
    Toy toy;
    const Walk w = walk(toy, p, a, a.find("3. "));
    CHECK(w.covered() > 0.85, "numbered lines: covered %.2f", w.covered());
}
// DS41_EDIT_COPY_GUTTER: an answer copies lines of a file that a tool showed with a number in front of each.
struct Pair { // the same request with the rule off and on
    Toy toy;
    std::unique_ptr<EditCopy> e[2];
    std::vector<int32_t> ids;
    Pair(const std::string& prompt, const std::string& answer) {
        const auto p = toy.encode(prompt); ids = toy.encode(answer);
        for (const int on : {0, 1}) { ds41::edit_copy::Params q; q.gutter = on; e[on] = std::make_unique<EditCopy>(tokenizer(toy), q); e[on]->store_prompt(p.data(), p.size()); e[on]->catch_up(); }
    }
    void append(int32_t t) { for (auto& x : e) x->append(t); }
    std::string text(const Draft& d) const { std::string s; for (int i = 0; i < d.n; ++i) s += toy.tok[static_cast<size_t>(d.token[i])]; return s; }
};
static bool same(const Draft& a, const Draft& b) { return a.n == b.n && std::equal(a.token, a.token + a.n, b.token) && std::equal(a.p, a.p + a.n, b.p) && std::equal(a.why, a.why + a.n, b.why); }
static const std::vector<std::string> kCode{"def first(value):", "    return longer_name(value)", "    # change the bound here", "", "if enabled:", "\tprint(first(value))", "", "", "else:",
                                            "    return empty_result()", "class Second(First):", "    def last(self):", "        self.closed = True"};
static std::string numbered(const std::vector<std::string>& lines, int from, const std::string& sep, size_t width, char fill, const std::string& nl) {
    std::string p;
    for (const auto& l : lines) { std::string n = std::to_string(from++); if (n.size() < width) n.insert(0, width - n.size(), fill); p += n + sep + l + nl; }
    return p;
}
static void test_line_numbers() {
    struct Form { const char* sep; size_t width; char fill; };
    for (const Form f : {Form{"\t", 0, ' '}, {"\t", 6, ' '}, {"→", 6, ' '}, {"→", 0, ' '}, {": ", 0, ' '}, {":", 0, ' '}, {"| ", 5, '0'}, {" | ", 0, ' '}}) for (const std::string nl : {"\n", "\r\n"}) for (const int from : {1, 95, 999994}) {
        const std::string p = "<file>\n" + numbered(kCode, from, f.sep, f.width, f.fill, nl);
        std::string a;
        for (const auto& l : kCode) a += l + nl;
        // Behind the first line break the next line is drafted as it stands behind its number, wherever a step begins.
        Pair q(p, a);
        std::vector<size_t> at{0}; // where the tokens begin
        for (const int32_t t : q.ids) at.push_back(at.back() + q.toy.tok[static_cast<size_t>(t)].size());
        for (size_t i = 0; i < q.ids.size(); ++i) {
            if (at[i] == kCode[0].size() + nl.size()) { // without the switch the number comes first here
                const std::string number = numbered({""}, from + 1, f.sep, f.width, f.fill, ""), x = q.text(q.e[0]->propose(15));
                CHECK(!x.empty() && x.compare(0, std::min(x.size(), number.size()), number, 0, std::min(x.size(), number.size())) == 0, "'%s' from %d, off: '%s'", f.sep, from, x.c_str());
            }
            for (const int ahead : {0, 1, 2}) {
                const size_t j = i + static_cast<size_t>(ahead);
                if (at[i] < kCode[0].size() + nl.size() || j >= q.ids.size()) continue;
                const Draft d = q.e[1]->propose(15, q.ids.data() + i, ahead);
                const std::string x = q.text(d), rest = a.substr(at[j]);
                CHECK(rest.compare(0, x.size(), x) == 0, "'%s' from %d, token %zu + %d: '%s' instead of '%.40s'", f.sep, from, i, ahead, x.c_str(), rest.c_str());
                CHECK(d.n >= std::min<int>(8, static_cast<int>(q.ids.size() - j) - 2), "'%s' from %d, token %zu + %d: only %d tokens", f.sep, from, i, ahead, d.n);
            }
            q.append(q.ids[i]);
        }
        // An answer that keeps the numbers gets the drafts it got before.
        Pair k(p, p);
        for (const int32_t t : k.ids) { CHECK(same(k.e[0]->propose(15), k.e[1]->propose(15)), "'%s' from %d: another draft for a line with its number", f.sep, from); k.append(t); }
    }
}
// What the draft goes on with once the answer has ended a line. `off`: the drafts are the ones without the rule.
static void test_line_numbers_kept() {
    const std::string a = "watch the first request finish\n", b = "check the second response time\n", c = "look at the third one as well\n";
    const auto next = [&](const std::string& p, const std::string& answer, bool* off = nullptr) {
        Pair q(p, answer);
        if (off) *off = true;
        for (const int32_t t : q.ids) { q.append(t); if (off) *off &= same(q.e[0]->propose(15), q.e[1]->propose(15)); }
        return q.text(q.e[1]->propose(15));
    };
    const auto starts = [](const std::string& s, const std::string& with) { return !with.empty() && s.compare(0, with.size(), with) == 0; };
    CHECK(starts(next("7\t" + a + "8\t" + b, a), "check the second"), "the first line is enough");
    CHECK(starts(next("7\t" + a + "8\t" + b, "x = \"" + a.substr(6)), "check the second"), "a line copied from its middle on");
    CHECK(starts(next("7\t" + a + "8\t        " + b, a), "        check"), "the spaces behind the number belong to the text");
    CHECK(starts(next("7\t8080: the first port\n8\t" + b, "8080: the first port\n"), "check the second"), "a number of the text with another separator");
    { // the cursor is set by the token with the line break itself
        int seen = 0;
        for (size_t n = 4; n < a.size(); ++n) {
            const std::string line = a.substr(a.size() - n), p = "7\t" + line + "8\t" + b;
            Pair q(p, line);
            for (size_t i = 0; i + 1 < q.ids.size(); ++i) q.append(q.ids[i]);
            if (q.ids.empty() || q.e[1]->cursor().on) continue;
            q.append(q.ids.back());
            if (q.e[1]->cursor().on) { ++seen; CHECK(q.e[1]->cursor().h == p.find("check") && q.e[1]->cursor().ft == p.find("check"), "set at the line break of '%s': at %u", line.c_str(), q.e[1]->cursor().h); }
        }
        CHECK(seen > 0, "no line sets the cursor with its last token");
    }
    // Is the space behind a colon one of the text? The first line of an answer often stands behind other text: `12: text` then.
    CHECK(starts(next("7:    " + a + "8:    " + b, "    " + a), "    check"), "the number and a colon, indented text");
    CHECK(starts(next("7:     " + a + "8:     " + b, "    " + a), "    check"), "the number, a colon and a space, indented text");
    CHECK(starts(next("7:     " + a + "8:     " + b, "    changed: " + a), "    check"), "the same behind a longer line");
    CHECK(starts(next("7:    " + a + "8: " + b, "    changed: " + a), " check"), "an indented line behind a longer one");
    CHECK(starts(next("7: " + a + "8: " + b, "x = \"" + a), "check"), "a first line behind other text");
    CHECK(starts(next("7:" + a + "8:    " + b, a), "    check"), "only the next line is indented");
    CHECK(starts(next("7:    " + a + "8:" + b, "    " + a), "check"), "the next line is not indented");
    CHECK(starts(next("7:    " + a + "8:" + b, "x = \"" + a), "check"), "the same behind other text");
    CHECK(starts(next("7:" + a + "8:    " + b, "    " + a), "    check"), "only the next line is indented, and the answer more");
    CHECK(starts(next("7: " + a + "8: " + b, "    " + a), "check"), "the answer is indented more");
    // The file was read twice, and an earlier edit has the text without numbers.
    CHECK(starts(next("7\t" + a + "8\t" + b + "9\t" + c + "again\n7\t" + a + "8\t" + b + "9\t" + c, a), "check the second"), "two places with numbers");
    CHECK(starts(next("7\t" + a + "8\t" + b + "9\t" + c + "edit\n" + a + b + c, a), "check the second"), "one place with numbers, one without");
    CHECK(next("7\t" + a + "8\t" + b + "again\n7\t" + a + "8\t" + c, a).empty(), "two places that go on differently behind the numbers");
    { // the field of the earlier text begins behind the number, too
        const std::string p = "7\t" + a + "8\t" + b;
        Pair q(p, a);
        for (const int32_t t : q.ids) q.append(t);
        CHECK(q.e[1]->cursor().h == p.find("check") && q.e[1]->cursor().ft == p.find("check"), "at %u, field at %u", q.e[1]->cursor().h, q.e[1]->cursor().ft);
    }
    bool off = false;
    std::string far; // too long to look for its start, whichever byte the search ends at
    for (int i = 0; i < 1500; ++i) far += "7\t";
    (void)next("Copy it.\n", "7\t" + a + "8\t" + b + a, &off); CHECK(off, "numbers of the answer itself");
    for (const std::string& p : {"7\t" + far + "x" + a + "8\t" + b, "7\t" + a + "9\t" + b, "7\t" + a + "7\t" + b, "7\t" + a + "8: " + b, "7\t" + a + b, a + "8\t" + b, "7. " + a + "8. " + b, "7," + a + "8," + b, "07:14:58 " + a + "07:14:59 " + b,
                                 "7\t" + a + "0000000008\t" + b, "7-" + a + "8-" + b, "7\t" + far + " " + a + "8\t" + b}) {
        (void)next(p, a + b, &off); CHECK(off, "no numbers of a tool: %.30s", p.c_str());
        (void)next(p, p, &off); CHECK(off, "the same, with the numbers: %.30s", p.c_str());
    }
    // Numbers that belong to the text and stay in the answer, also where the line was changed or left its beginning out.
    for (const std::string sep : {": ", " | ", "\t"}) {
        const std::string log = "1" + sep + a + "2" + sep + b + "3" + sep + c;
        (void)next(log, log, &off); CHECK(off, "a log with its numbers");
        (void)next(log, "1" + sep + "changed: " + a + "2" + sep + b, &off); CHECK(off, "a changed line with its number");
        (void)next(log, "4" + sep + a + "5" + sep + b, &off); CHECK(off, "lines with other numbers");
    }
}
static void test_line_numbers_switch() {
    using ds41::edit_copy::Config;
    const auto at = [](const char* v) { v ? setenv("DS41_EDIT_COPY_GUTTER", v, 1) : unsetenv("DS41_EDIT_COPY_GUTTER"); bool on = true; for (int w = 1; w <= 4; ++w) on &= Config::from_env(w).gutter; unsetenv("DS41_EDIT_COPY_GUTTER"); return on; };
    for (const char* v : {static_cast<const char*>(nullptr), "", "0", "2", "yes"}) CHECK(!at(v), "off: %s", v ? v : "unset");
    CHECK(at("1") && !ds41::edit_copy::Params{}.gutter, "on with 1 only");
    const auto logged = [&](const char* v) { // what the log says about a value
        std::FILE* f = std::tmpfile(); std::fflush(stderr);
        const int old = dup(2); dup2(fileno(f), 2); at(v); std::fflush(stderr); dup2(old, 2); close(old);
        std::rewind(f); char s[4096]; const size_t n = std::fread(s, 1, sizeof s, f); std::fclose(f);
        return std::string(s, n).find("DS41_EDIT_COPY_GUTTER is neither 0 nor 1") != std::string::npos;
    };
    CHECK(logged("2") && logged("yes") && logged("1 "), "a wrong value is not in the log");
    CHECK(!logged(nullptr) && !logged("") && !logged("0") && !logged("1"), "a line in the log for a good value");
    setenv("DS41_EDIT_COPY", "12", 1); CHECK(at("1") && !at("0"), "with a number of tokens"); unsetenv("DS41_EDIT_COPY");
    std::ifstream f("src/engine/14_c_api.cuh");
    const std::string api((std::istreambuf_iterator<char>(f)), {});
    CHECK(api.find("copies.gutter = engine->edit_copy_cfg.gutter;") != std::string::npos && api.find("}}, copies);") != std::string::npos, "a request gets the switch");
}
// The next value of a column is looked for in the first 16,000 bytes of its line, so a line of several MB costs nothing.
static void test_long_line() {
    for (const size_t len : {size_t{100}, size_t{15000}, size_t{20000}}) {
        std::string p = "id,name,town,sum\n", a = "[\n", name = "Elblag";
        while (name.size() < len) name += " x";
        for (int i = 0; i < 6; ++i) {
            p += std::to_string(4100 + i * 37) + "," + (i == 5 ? name : kNames[i]) + "," + kTowns[i] + "," + std::to_string(17 * i + 230) + "\n";
            a += "  {\n    \"town\": \"" + (i == 5 ? std::string() : std::string(kTowns[i]) + "\",\n    \"number\": " + std::to_string(4100 + i * 37) + "\n  },\n");
        }
        Toy toy;
        EditCopy e(tokenizer(toy));
        for (const int32_t t : toy.encode(p)) e.append(t);
        e.begin_answer();
        e.append(0);
        for (const int32_t t : toy.encode(a)) e.append(t);
        const Draft d = e.propose(8);
        const bool found = d.n > 0 && toy.tok[static_cast<size_t>(d.token[0])] == kTowns[5];
        CHECK(found == (len < 16000), "a value behind %zu bytes of its line: %s", len, found ? "found" : "not found");
        CHECK(found || d.n == 0, "no guess instead of a value that is too far away");
    }
}
// The value begins `at` bytes behind the start of its line: it is drafted as a whole or not at all, also where the limit
// cuts it or one of its letters.
static void test_cut_at_the_limit() {
    for (const std::string town : {"Sopot", "Pozna\xC5\x84", "Kyoto \xE4\xBA\xAC"})
        for (const std::string fill : {"x", "\xC5\xBC"}) // the letters in front of it, one and two bytes long
            for (size_t at = 15970; at <= 16012; ++at) {
                std::string p = "id,name,town,sum\n", a = "[\n", name;
                while (name.size() + 6 + fill.size() <= at) name += fill;
                name.resize(at - 6, ' '); // behind "4285," and in front of ","
                for (int i = 0; i < 6; ++i) {
                    p += std::to_string(4100 + i * 37) + "," + (i == 5 ? name : kNames[i]) + "," + (i == 5 ? town : kTowns[i]) + "," + std::to_string(17 * i + 230) + "\n";
                    a += "  {\n    \"town\": \"" + (i == 5 ? std::string() : std::string(kTowns[i]) + "\",\n    \"number\": " + std::to_string(4100 + i * 37) + "\n  },\n");
                }
                Toy toy;
                EditCopy e(tokenizer(toy));
                for (const int32_t t : toy.encode(p)) e.append(t);
                e.begin_answer();
                e.append(0);
                for (const int32_t t : toy.encode(a)) e.append(t);
                const Draft d = e.propose(8);
                std::string text;
                for (int i = 0; i < d.n; ++i) text += toy.tok[static_cast<size_t>(d.token[i])];
                const bool whole = at + town.size() < 16000; // the comma behind it is in reach
                CHECK(whole ? text.compare(0, town.size(), town) == 0 : text.empty(), "%zu bytes at %zu: '%s'", town.size(), at, text.c_str());
            }
}
// Columns are counted from the start of a line. The town stands so far inside its line that this start is not looked for,
// so it gives no place for the name behind it, above all not the one of another column.
static void test_no_start_of_line() {
    for (const size_t len : {size_t{100}, size_t{3000}}) {
        std::string p = "id,note,town,name,rank,sum\n", a = "[\n", note = "short";
        for (int i = 0; i < 6; ++i) {
            if (i == 5) while (note.size() < len) note += " x";
            p += std::to_string(4100 + i * 37) + "," + note + "," + kTowns[i] + "," + kNames[i] + "," + "rank" + kTowns[9 - i] + "," + std::to_string(17 * i + 230) + "\n";
            a += "  {\n    \"town\": \"" + std::string(kTowns[i]) + "\",\n    \"name\": \"" + (i == 5 ? std::string() : std::string(kNames[i]) + "\"\n  },\n");
        }
        Toy toy;
        EditCopy e(tokenizer(toy));
        for (const int32_t t : toy.encode(p)) e.append(t);
        e.begin_answer();
        e.append(0);
        for (const int32_t t : toy.encode(a)) e.append(t);
        const Draft d = e.propose(8);
        std::string text;
        for (int i = 0; i < d.n; ++i) text += toy.tok[static_cast<size_t>(d.token[i])];
        CHECK(len == 100 ? text.compare(0, 6, "Feliks") == 0 : text.empty(), "behind %zu bytes: '%s'", len, text.c_str());
    }
}
static void test_renamed_word() {
    std::string p = "def load(path):\n", a;
    for (int i = 0; i < 9; ++i) p += "    " + std::string(kNames[i]) + " = parse(path, " + kTowns[i] + ")\n";
    a = p; for (size_t i; (i = a.find("path")) != std::string::npos;) a.replace(i, 4, "source_file");
    Toy toy;
    const Walk w = walk(toy, p, a, a.find(kNames[2]));
    CHECK(w.covered() > 0.85, "renamed word: covered %.2f", w.covered());
}
static void test_special_tokens() { // the tags of a call are special tokens: they are drafted like the text around them
    Toy toy;
    std::vector<int32_t> call;
    const auto text = [&](const char* s) { for (const int32_t t : toy.encode(s)) call.push_back(t); };
    text("<"); call.push_back(0); text("invoke name=\"move\">\n<"); call.push_back(0); text("parameter name=\"from\">Gdynia</"); call.push_back(0); text("parameter>\n");
    EditCopy e(tokenizer(toy));
    for (const int32_t t : toy.encode("Earlier call:\n")) e.append(t);
    for (const int32_t t : call) e.append(t);
    e.begin_answer();
    for (const int32_t t : toy.encode("Now the same again.\n")) e.append(t);
    for (int i = 0; i < 4; ++i) e.append(call[static_cast<size_t>(i)]);
    const int left = static_cast<int>(call.size()) - 4, tag = static_cast<int>(std::find(call.begin() + 4, call.end(), 0) - call.begin()) - 4;
    const Draft d = e.propose(left - 1);
    CHECK(tag < left - 2 && d.n == left - 1 && std::equal(d.token, d.token + d.n, call.begin() + 4), "%d of %d tokens", d.n, left);
    const Draft t = e.propose(left - tag - 2, call.data() + 4, tag + 1); // behind tokens of the drafter, the last one a tag
    CHECK(t.n == left - tag - 2 && std::equal(t.token, t.token + t.n, call.begin() + 5 + tag), "%d of %d tokens", t.n, left - tag - 2);
}
// The same agreement of more than 32 bytes promises more in an answer that has been copying than behind 200 new words.
static void test_first_copy() {
    const std::string line = "Concurrency is about the structure of a program that is organized so that many tasks can make progress.\n";
    const std::string start = "Concurrency is about the structure of a program";
    std::string fresh;
    for (int i = 0; i < 200; ++i) { fresh += " n"; for (int x = i + 1; x > 0; x /= 26) fresh += static_cast<char>('a' + x % 26); }
    float p[2]{}; int why[2]{};
    for (const int copying : {0, 1}) {
        Toy toy;
        EditCopy e(tokenizer(toy));
        for (const int32_t t : toy.encode("Two notes.\n" + line)) e.append(t);
        e.begin_answer();
        if (copying) for (const int32_t t : toy.encode(line)) e.append(t);
        else for (const int32_t t : toy.encode(fresh + ".\n")) e.append(t);
        for (const int32_t t : toy.encode(start)) e.append(t);
        const Draft d = e.propose(8);
        CHECK(d.n > 0, "no draft"); p[copying] = d.p[0]; why[copying] = d.why[0];
    }
    CHECK(p[0] < p[1] - 0.1f && why[0] == 1 && why[1] >= 2, "chance %.2f (%d) behind new words, %.2f (%d) in a copy", p[0], why[0], p[1], why[1]);
}
static void test_disagreement() {
    Toy toy;
    EditCopy e(tokenizer(toy));
    for (const int32_t t : toy.encode("The gate of the garden is open today.\nThe gate of the garden is shut today.\n")) e.append(t);
    e.begin_answer();
    for (const int32_t t : toy.encode("So the answer. The gate of the garden is")) e.append(t);
    CHECK(e.propose(8).n == 0, "two places that go on differently must give nothing");
    CHECK(e.propose(0).n == 0, "no room, no draft");
}
// The answer copies the last lines in front of it to their end and past it.
static void test_end_of_prompt() {
    const std::string p = "The keys are in the drawer.\nThe lamp belongs to the neighbour of my aunt.\nPlease water the roses on Friday";
    const std::string a = "The lamp belongs to the neighbour of my aunt.\nPlease water the roses on Friday";
    Toy toy;
    const auto prompt = toy.encode(p), answer = toy.encode(a);
    EditCopy e(tokenizer(toy));
    CHECK(e.propose(8).n == 0, "no text");
    for (const int32_t t : prompt) e.append(t);
    CHECK(e.propose(8).n == 0, "no answer yet");
    e.begin_answer();
    CHECK(e.propose(8).n == 0, "nothing answered yet");
    int longest = 0;
    for (size_t i = 0; i < answer.size(); ++i) {
        for (int cap = 1; cap <= Draft::kMax; ++cap) {
            const Draft d = e.propose(cap);
            CHECK(d.n <= cap, "%d tokens, room for %d", d.n, cap);
            for (int j = 0; j < d.n && i + static_cast<size_t>(j) < answer.size(); ++j) CHECK(d.token[j] == answer[i + static_cast<size_t>(j)], "token %d at %zu", j, i);
            longest = std::max(longest, d.n);
        }
        for (size_t n = 1; i + n <= answer.size(); ++n) { // behind drafted tokens that reach the end
            const Draft d = e.propose(Draft::kMax, answer.data() + i, static_cast<int>(n));
            for (int j = 0; j < d.n && i + n + static_cast<size_t>(j) < answer.size(); ++j) CHECK(d.token[j] == answer[i + n + static_cast<size_t>(j)], "token %d behind %zu", j, n);
        }
        e.append(answer[i]);
    }
    CHECK(longest > 4, "only %d tokens", longest);
    (void)e.propose(Draft::kMax);
    for (const size_t n : {size_t{0}, size_t{1}}) { // a prompt of no or one token
        EditCopy s(tokenizer(toy));
        for (size_t i = 0; i < n; ++i) s.append(prompt[i]);
        s.begin_answer();
        for (const int32_t t : answer) { (void)s.propose(Draft::kMax); s.append(t); }
    }
}
// The answer copies whole messages of the conversation. A draft ends with the token that ends an answer, and never holds
// the beginning of the next message.
static void test_end_of_message(int32_t next) { // `next`: starts the message behind the answer
    Toy toy;
    const auto question = toy.encode("The keys are in the drawer.\nThe lamp belongs to the neighbour of my aunt.\nPlease water the roses on Friday.\n");
    auto call = toy.encode("The table is in the cellar and the ladder stands behind the garage.\n<");
    call.push_back(0);
    for (const int32_t t : toy.encode("move name=\"ladder\">\n")) call.push_back(t);
    std::vector<int32_t> prompt{Toy::kUser};
    const auto put = [&](const std::vector<int32_t>& v) { prompt.insert(prompt.end(), v.begin(), v.end()); };
    put(question); prompt.push_back(Toy::kAssistant);
    put(call); prompt.push_back(Toy::kEnd); prompt.push_back(next);
    put(toy.encode("Now write the whole letter once more and change nothing at all.\n")); prompt.push_back(Toy::kAssistant);
    call.push_back(Toy::kEnd);
    for (const auto& answer : {question, call}) {
        EditCopy e(tokenizer(toy));
        e.store_prompt(prompt.data(), prompt.size());
        int tags = 0, whole = 0;
        for (size_t i = 0; i < answer.size(); ++i) {
            e.catch_up();
            const int left = static_cast<int>(answer.size() - i);
            const Draft d = e.propose(Draft::kMax);
            const bool right = std::equal(d.token, d.token + std::min(d.n, left), answer.begin() + static_cast<std::ptrdiff_t>(i));
            CHECK(!right || d.n <= left, "%d tokens, %d left", d.n, left);
            for (int k = 0; k < d.n; ++k) CHECK(d.token[k] != Toy::kUser && d.token[k] != Toy::kAssistant && (d.token[k] != Toy::kEnd || k == d.n - 1), "token %d of the next message", k);
            tags += static_cast<int>(std::count(d.token, d.token + d.n, 0)); whole += right && d.n == left;
            for (int n = 1; n <= left; ++n) {
                const Draft t = e.propose(Draft::kMax, answer.data() + i, n);
                CHECK(t.n <= left - n, "%d tokens behind %d, %d left", t.n, n, left);
                CHECK(t.n == 0 || answer[i + static_cast<size_t>(n) - 1] != Toy::kEnd, "a draft behind the end of the answer");
            }
            e.store(answer[i]);
        }
        CHECK(whole > 0, "no draft reaches the end of the message");
        CHECK(answer.back() != Toy::kEnd || tags > 0, "the tag of the call is not drafted");
    }
}
// Requests come and go in a few slots, some continue a prompt or a whole earlier turn that another request still holds,
// and some are dropped in the middle. Each one has words and special tokens of its own: a draft may only hold those that
// its request has seen, and is the one a request alone on the machine would get.
static void test_slots_and_forks(uint32_t seed) {
    std::mt19937 g(seed);
    const auto r = [&](int n) { return static_cast<int>(g() % static_cast<uint32_t>(n)); };
    Toy toy;
    constexpr int kSpecials = 127; // tokens 1 to 126 have no text either
    toy.tok.resize(kSpecials);
    struct Request { std::unique_ptr<EditCopy> copy; std::vector<int32_t> seen; size_t prompt = 0; int words = 0; std::vector<Draft> drafts; };
    std::vector<Request> slot(3), gone;
    int born = 0, drafted = 0, tags = 0, forks = 0;
    const auto word = [&](int who, int i) { std::string s = "w"; for (int x = who * 8 + i; x > 0; x /= 26) s += static_cast<char>('a' + x % 26); return s; };
    const auto line = [&](int who) { return "- " + word(who, r(8)) + " meets " + word(who, r(8)) + " at " + word(who, r(8)) + " for " + std::to_string(10 + r(90)) + " days.\n"; };
    const auto special = [&](int who) { return 1 + (who * 6 + r(6)) % (kSpecials - 1); };
    const auto start = [&](std::vector<int32_t> prompt) {
        Request q;
        q.copy = std::make_unique<EditCopy>(tokenizer(toy));
        q.copy->store_prompt(prompt.data(), prompt.size());
        q.prompt = prompt.size(); q.seen = std::move(prompt); q.words = ++born;
        return q;
    };
    for (int step = 0; step < 90; ++step) {
        Request& q = slot[static_cast<size_t>(r(3))];
        const Request& other = slot[static_cast<size_t>(r(3))];
        if (!q.copy || r(8) == 0) { // the slot is given to a new request, whatever the old one was doing
            std::vector<int32_t> prompt;
            if (other.copy && r(2)) { prompt.assign(other.seen.begin(), other.seen.begin() + static_cast<std::ptrdiff_t>(r(2) ? other.seen.size() : other.prompt / 2)); ++forks; }
            std::string own;
            for (int i = 0; i < 5; ++i) own += line(born + 1);
            for (const int32_t t : toy.encode(own)) { prompt.push_back(t); if (r(6) == 0) prompt.push_back(special(born + 1)); }
            if (q.copy) { q.copy.reset(); gone.push_back(std::move(q)); }
            q = start(std::move(prompt));
        }
        std::vector<int32_t> more;
        if (r(4)) { const size_t at = static_cast<size_t>(r(static_cast<int>(q.seen.size()))); more.assign(q.seen.begin() + static_cast<std::ptrdiff_t>(at), q.seen.begin() + static_cast<std::ptrdiff_t>(std::min(at + 30, q.seen.size()))); }
        else more = toy.encode(line(q.words));
        if (r(2)) for (int i = 1 + r(3); i > 0; --i) { // small changes, also right at a special token
            const auto at = more.begin() + r(static_cast<int>(more.size()));
            if (const int kind = r(3); kind == 0) *at = special(q.words); else if (kind == 1) more.insert(at, special(q.words)); else if (more.size() > 1) more.erase(at);
        }
        for (const int32_t t : more) {
            q.copy->catch_up();
            const Draft d = q.copy->propose(15);
            for (int i = 0; i < d.n; ++i) {
                const std::string& s = toy.tok[static_cast<size_t>(d.token[i])];
                if (!s.empty() && s.find('w') == std::string::npos) continue;
                ++(s.empty() ? tags : drafted);
                CHECK(std::find(q.seen.begin(), q.seen.end(), d.token[i]) != q.seen.end(), "token %d '%s' of another request", d.token[i], s.c_str());
            }
            q.copy->store(t); q.seen.push_back(t); q.drafts.push_back(d);
        }
    }
    for (auto& q : slot) if (q.copy) { q.copy.reset(); gone.push_back(std::move(q)); }
    for (const Request& q : gone) { // each request again, with nobody beside it
        EditCopy alone(tokenizer(toy));
        for (size_t i = 0; i < q.prompt; ++i) alone.append(q.seen[i]);
        alone.begin_answer();
        for (size_t i = q.prompt; i < q.seen.size(); ++i) {
            const Draft x = alone.propose(15); const Draft& y = q.drafts[i - q.prompt];
            CHECK(x.n == y.n && std::equal(x.token, x.token + x.n, y.token) && std::equal(x.p, x.p + x.n, y.p), "request %d, token %zu: not the draft of the request alone", q.words, i - q.prompt);
            alone.append(q.seen[i]);
        }
    }
    CHECK(drafted > 0 && tags > 0 && forks > 0, "%d words and %d special tokens drafted, %d forks", drafted, tags, forks);
}
// Special tokens with numbers up to the last one of the model come out as they went in.
static void test_special_numbers() {
    Toy toy;
    toy.tok.resize(static_cast<size_t>(ds41::kVocabSize));
    for (int32_t id : {4, 63, 64, 127, 128, 4095, 4096, 128127, 128255, 128895, ds41::kVocabSize - 1}) {
        std::vector<int32_t> line = toy.encode("The sign on the gate says ");
        const size_t at = line.size();
        line.push_back(id);
        for (const int32_t t : toy.encode("and there is nothing else.\n")) line.push_back(t);
        EditCopy e(tokenizer(toy));
        for (const int32_t t : line) e.append(t);
        e.begin_answer();
        for (size_t i = 0; i < at; ++i) e.append(line[i]);
        const Draft d = e.propose(Draft::kMax);
        CHECK(d.n > 1 && d.token[0] == id && d.token[1] == line[at + 1], "special token %d: %d drafts, the first %d", id, d.n, d.n ? d.token[0] : -1);
    }
}
// A word may hold the byte 0xFF, which marks a special token in the text. Here a word and the two bytes behind it spell the
// mark of a special token with the number of the word. It is none, and nothing behind the end of the text is read.
static void test_word_like_a_mark() {
    struct Bytes { // every byte is a token, and one word has two
        int32_t word; std::string text; std::vector<std::string> byte;
    };
    const auto text = [](void* c, int32_t id) -> std::string_view {
        const auto& v = *static_cast<Bytes*>(c);
        return id == v.word ? std::string_view(v.text) : id >= 4 && id < 260 ? std::string_view(v.byte[static_cast<size_t>(id - 4)]) : std::string_view();
    };
    const auto encode = [](void*, const uint8_t* s, int n, int32_t* out, int cap) { for (int i = 0; i < n && n <= cap; ++i) out[i] = s[i] + 4; return n <= cap ? n : -1; };
    for (const int bits : {6, 7}) {
        const int32_t low = (1 << bits) - 1, word = bits == 6 ? 1 << 12 | 1 << 6 | 2 : low << 7 | low; // 7: both bytes behind it are 0xFF
        const int32_t first = word >> 2 * bits, b1 = 0x80 | (word >> bits & low), b2 = 0x80 | (word & low);
        Bytes v{word, {static_cast<char>(0xFF), static_cast<char>(0x80 | first)}, {}};
        for (int i = 0; i < 256; ++i) v.byte.emplace_back(1, static_cast<char>(i));
        EditCopy e({&v, text, encode, Toy::kEnd, Toy::kUser, Toy::kAssistant});
        const std::string before = "match_prefix_01 ";
        for (const char c : before) e.append(static_cast<uint8_t>(c) + 4);
        for (const int32_t t : {word, b1 + 4, b2 + 4, 'a' + 4}) e.append(t);
        e.begin_answer();
        for (const char c : before) e.append(static_cast<uint8_t>(c) + 4);
        for (int n = 0; n <= 1; ++n) {
            const Draft d = e.propose(Draft::kMax, &word, n);
            CHECK(d.n == 0 || d.token[0] == (n ? b1 + 4 : word), "%d bits, %d known: %d comes behind it", bits, n, d.token[0]);
        }
    }
}
// Broken text that spells special token 257, which only the request beside this one has seen: it must not come out.
static void test_special_token_of_another() {
    Toy toy;
    toy.tok.resize(300);
    EditCopy other(tokenizer(toy)), e(tokenizer(toy));
    other.append(257);
    const std::string line = "The sign on the old gate says #\xFF\x80\x84\x81# and nothing else.\n";
    for (const int32_t t : toy.encode(line)) e.append(t);
    e.begin_answer();
    int drafted = 0;
    for (const int32_t t : toy.encode("The sign on the old gate says")) {
        e.append(t);
        const Draft d = e.propose(Draft::kMax);
        drafted += d.n;
        for (int i = 0; i < d.n; ++i) CHECK(d.token[i] != 257, "special token of another request");
    }
    CHECK(drafted > 0, "nothing drafted");
}
static void test_random(uint32_t seed) { // pieces of earlier text with random changes, special tokens and any byte
    std::mt19937 g(seed);
    const auto r = [&](int n) { return static_cast<int>(g() % static_cast<uint32_t>(n)); };
    static const char kBytes[] = "ab c,\n\"0129:{}[]|= -._x\t\xC5\x82\xFF\x01<>'";
    Toy toy;
    std::string all;
    const auto noise = [&](int n) { std::string s; while (n-- > 0) s += kBytes[r(static_cast<int>(sizeof(kBytes)) - 1)]; return s; };
    ds41::edit_copy::Params params;
    params.gutter = seed % 2;
    EditCopy e(tokenizer(toy), params), twin(tokenizer(toy), params);
    all = noise(400);
    if (params.gutter) for (int i = 0; i < 30; ++i) all += std::to_string(i + 90) + "\t" + noise(r(12)) + "\n";
    const auto prompt = toy.encode(all);
    for (const int32_t t : prompt) e.append(t);
    e.begin_answer(); twin.store_prompt(prompt.data(), prompt.size());
    for (int k = 0; k < 60; ++k) {
        std::string s;
        if (r(5)) { const int at = r(static_cast<int>(all.size())); s = all.substr(static_cast<size_t>(at), static_cast<size_t>(1 + r(120))); if (r(2)) s.replace(static_cast<size_t>(r(static_cast<int>(s.size()))), static_cast<size_t>(r(4)), noise(r(5))); }
        else s = noise(1 + r(20));
        all += s;
        for (const int32_t t : toy.encode(s)) {
            const Draft d = e.propose(1 + r(Draft::kMax));
            CHECK(d.n >= 0 && d.n <= Draft::kMax, "length");
            for (int i = 0; i < d.n; ++i) CHECK(d.token[i] >= 0 && d.token[i] < static_cast<int32_t>(toy.tok.size()) && d.p[i] >= 0.f && d.p[i] <= 1.f, "token or chance");
            if (d.n > 1) (void)e.propose(8, d.token, 1 + r(d.n - 1));
            e.append(t); twin.store(t);
        }
        if (r(20) == 0) { e.append(0); twin.store(0); all += ' '; }
        if (r(3)) continue; // other requests run
        CHECK(twin.propose(15).n == 0, "a draft while tokens wait");
        twin.catch_up();
        const Draft x = e.propose(15), y = twin.propose(15);
        CHECK(x.n == y.n && std::equal(x.token, x.token + x.n, y.token) && std::equal(x.p, x.p + x.n, y.p), "the draft depends on the committed tokens alone");
    }
}

// A server from before ds41_engine_set_tokenizer() gives no tokenizer. Then a request has no cursor and nothing is drafted.
static void test_without_a_tokenizer() {
    CHECK(ds41_tokenizer_t{}.encode == nullptr, "an engine without a tokenizer must see none");
    std::ifstream f("src/engine/14_c_api.cuh");
    const std::string api((std::istreambuf_iterator<char>(f)), {});
    const size_t guard = api.find("if (engine->edit_copy_cfg.max_k > 0 && engine->tokenizer.encode != nullptr) {");
    CHECK(guard != std::string::npos && api.find("make_unique<ds41::edit_copy::EditCopy>") > guard, "the cursor is made without a tokenizer");
}

// With the B2 adapter a request has a budget of drafts (p36c::PrimaryBudget). Every draft of a step is charged to it, so a
// copy behind the drafter's tokens has to stay inside it as well.
static void test_draft_budget() {
    std::ifstream f("src/engine/12_step_tp4.cuh");
    const std::string step((std::istreambuf_iterator<char>(f)), {});
    const size_t cap = step.find("\n                        if (budget_step) most = std::min(most, b2_k_limit);");
    const size_t use = step.find("most - sds.k_neural, (max_model_len - 1)");
    CHECK(cap != std::string::npos && use != std::string::npos && cap < use, "a copy behind the drafter ignores the draft budget");
}

// Memory may run out in any call of a step: the copies end, the request goes on without a draft of theirs, and no error
// reaches the step, which would stop every node.
static void test_out_of_memory() {
    Toy toy;
    std::string text;
    for (int i = 0; i < 12; ++i) text += "{\"id\": " + std::to_string(100 + i) + ", \"name\": \"item\", \"state\": \"open\"}\n";
    const auto prompt = toy.encode(text), answer = toy.encode(text.substr(0, 200));
    auto tk = tokenizer(toy); // the tokenizer of the server has its own memory
    tk.text = [](void* c, int32_t id) { const long room = std::exchange(g_room, -1); const auto v = toy_text(c, id); g_room = room; return v; };
    tk.encode = [](void* c, const uint8_t* t, int n, int32_t* out, int cap) {
        const long room = std::exchange(g_room, -1); const int k = toy_encode(c, t, n, out, cap); g_room = room; return k; };
    enum Call { kCommit, kDraft, kSuffix, kNone }; // kSuffix: the draft goes on behind two tokens of the drafter
    int drafted = 0; // from the token of the failure on
    const auto runs_out = [&](Call call, size_t at, long room) { // in `call` at token `at` of the answer, after `room` allocations
        auto e = std::make_unique<EditCopy>(tk);
        drafted = 0; g_ran_out = false;
        for (size_t i = 0; i < answer.size(); ++i) {
            g_room = call == kCommit && i == at ? room : -1;
            ds41::edit_copy::commit(e, prompt, answer[i]);
            const int ahead = call == kSuffix && i + 2 < answer.size() ? 2 : 0;
            g_room = (call == kDraft || call == kSuffix) && i == at ? room : -1;
            const int n = ds41::edit_copy::draft(e, 8, answer.data() + i + 1, ahead).n;
            g_room = -1;
            if (i >= at) drafted += n;
        }
        CHECK(g_ran_out == !e, "call %d at %zu, allocation %ld", call, at, room);
        return g_ran_out;
    };
    for (const size_t at : {size_t{0}, answer.size() / 2}) {
        CHECK(!runs_out(kNone, at, 0) && drafted > 0, "drafts with enough memory");
        for (const Call c : {kCommit, kDraft, kSuffix}) {
            long room = 0;
            while (runs_out(c, at, room)) { CHECK(drafted == 0, "call %d, allocation %ld", c, room); ++room; }
            CHECK(room > 0 || (at > 0 && c == kCommit), "call %d allocates nothing", c);
        }
    }
    Draft d;
    for (d.n = 0; d.n < 11; ++d.n) d.token[d.n] = 100 + d.n;
    std::vector<int32_t> ids;
    g_room = 0; g_ran_out = false;
    const bool refused = !ds41::edit_copy::take(d, 11, ids) && ids.empty();
    g_room = -1;
    CHECK(refused && g_ran_out, "no memory for the tokens of a copy");
    CHECK(ds41::edit_copy::take(d, 11, ids) && ids.size() == 11 && ids[0] == 100 && ids[10] == 110, "the tokens of a copy");
    std::ifstream api("src/engine/14_c_api.cuh"), step("src/engine/12_step_tp4.cuh");
    const std::string c_api((std::istreambuf_iterator<char>(api)), {}), s12((std::istreambuf_iterator<char>(step)), {});
    const size_t texts = c_api.find("(void)tokenizer->token_text(tokenizer->ctx, 0, &text);");
    CHECK(texts != std::string::npos && c_api.find("engine->tokenizer = *tokenizer;", texts) != std::string::npos, "the texts exist before the tokenizer is used");
    CHECK(s12.find("ds41::edit_copy::take(draft, k, sds.copy_tokens)") != std::string::npos &&
          s12.find("ds41::edit_copy::take(draft, n, sds.sam_chain_tokens)") != std::string::npos &&
          s12.find("assign(draft.token") == std::string::npos, "the step takes the tokens of a copy with take()");
    for (const char* file : {"src/engine/01_request_state.cuh", "src/engine/12_step_tp4.cuh"}) {
        std::ifstream f(file);
        const std::string code((std::istreambuf_iterator<char>(f)), {});
        CHECK(code.find("edit_copy::") != std::string::npos && code.find("edit_copy->") == std::string::npos, "%s passes the guards", file);
    }
}

// Several chats at once: what one of them enters the shared row budget with.
static void test_offer() {
    using ds41::edit_copy::Offer; using ds41::edit_copy::offer;
    Toy toy;
    std::string text;
    for (int i = 0; i < 40; ++i) text += "{\"id\": " + std::to_string(100 + i) + ", \"name\": \"item\", \"state\": \"open\"}\n";
    const auto prompt = toy.encode(text), answer = toy.encode(text.substr(0, 900));
    const auto other = toy.encode("The river was high that spring and nobody in the village wanted to cross it before the bridge had been looked at.");
    const auto behind_with = [&](const std::vector<int32_t>& p, const std::vector<int32_t>& a, size_t n) { // its text still waits
        auto e = std::make_unique<EditCopy>(tokenizer(toy));
        for (size_t i = 0; i < n; ++i) ds41::edit_copy::commit(e, p, a[i]);
        return e;
    };
    const auto chat = [&](const std::vector<int32_t>& p, const std::vector<int32_t>& a, size_t n) {
        auto e = behind_with(p, a, n);
        e->catch_up();
        return e;
    };
    constexpr size_t at = 60;
    { // no drafter, or one that is unsure: the copy alone. One that is sure of the same tokens: the copy goes on behind them.
        auto e = chat(prompt, answer, at);
        const Draft d = e->propose(15), behind = e->propose(12, answer.data() + at, 3);
        CHECK(d.n == 15 && behind.n == 12, "the answer copies: %d and %d tokens", d.n, behind.n);
        for (const bool drafter : {false, true}) {
            std::vector<float> s;
            if (drafter) s = {0.4f, 0.1f, 0.05f};
            std::vector<int32_t> copy;
            CHECK(offer(e, 15, answer.data() + at, s, copy) == Offer::kInstead && copy.size() == 15 && s.size() == 15, "a copy instead");
            float all = 1.f;
            for (size_t j = 0; j < s.size(); ++j) CHECK(copy[j] == d.token[j] && s[j] == (all *= d.p[j]), "token %zu of the copy", j);
        }
        std::vector<float> s{0.99f, 0.98f, 0.97f};
        std::vector<int32_t> copy;
        CHECK(offer(e, 15, answer.data() + at, s, copy) == Offer::kBehind && copy.size() == 12 && s.size() == 15, "a copy behind the drafter");
        CHECK(s[0] == 0.99f && s[2] == 0.97f && s[3] == 0.97f * behind.p[0], "the chances go on from the drafter's");
        for (size_t j = 0; j < copy.size(); ++j) CHECK(copy[j] == behind.token[j] && (j == 0 || s[3 + j] <= s[2 + j]), "token %zu behind the drafter", j);
        for (const int cap : {-1, 0, 1, 2, 3, 4, 5, 9}) { // never more than the rows and the request allow, never one token alone
            std::vector<float> c{0.99f, 0.98f, 0.97f};
            std::vector<int32_t> t;
            const Offer o = offer(e, cap, answer.data() + at, c, t);
            CHECK(o == Offer::kNoCopy ? t.empty() && c.size() == 3 : static_cast<int>(c.size()) <= cap && t.size() >= 2, "at most %d drafts", cap);
            CHECK(o == Offer::kNoCopy || c.size() == t.size() + (o == Offer::kBehind ? 3u : 0u), "a chance for every draft, at most %d", cap);
        }
    }
    { // the drafter's tokens are not in the copy: nothing goes behind them
        auto e = chat(prompt, answer, at);
        std::vector<float> s{0.99f, 0.98f, 0.97f};
        std::vector<int32_t> copy;
        const Offer o = offer(e, 5, other.data(), s, copy);
        CHECK(o == Offer::kNoCopy && s.size() == 3 && copy.empty(), "the drafter leaves the copy");
    }
    { // an answer that does not copy gets none, even where a passage repeats
        std::vector<int32_t> a;
        std::mt19937 rng(7);
        while (a.size() < 300) a.push_back(other[rng() % other.size()]);
        a.insert(a.end(), answer.begin(), answer.begin() + 30);
        auto e = chat(prompt, a, a.size());
        std::vector<float> c;
        std::vector<int32_t> copy;
        CHECK(e->propose(15).n >= 2 && !e->right_one_in(ds41::edit_copy::kChatsRightOneIn), "there is a copy, but little was copied so far");
        CHECK(offer(e, 15, nullptr, c, copy) == Offer::kNoCopy && c.empty() && copy.empty(), "no copy in an answer that does not copy");
    }
    { // a chat comes back after a long answer: a step works through a part of it, and until all is done there is no copy
        auto e = behind_with(prompt, answer, answer.size() - 20), twin = chat(prompt, answer, answer.size() - 20);
        const Draft d = twin->propose(15);
        int steps = 0;
        std::vector<float> s;
        std::vector<int32_t> copy;
        while (steps < 100 && offer(e, 15, nullptr, s, copy) == Offer::kNoCopy) ++steps;
        CHECK(copy.size() == static_cast<size_t>(d.n) && std::equal(copy.begin(), copy.end(), d.token), "the same copy as without the wait");
        const int full = static_cast<int>((answer.size() - 20) / ds41::edit_copy::kChatsLearnMost); // the prompt takes a part of the first step
        CHECK(steps == full || steps == full + 1, "%d steps for %zu tokens", steps, answer.size() - 20);
    }
    { // the same for a long prompt: a part of it per step
        std::vector<int32_t> book;
        while (book.size() < 30000) book.insert(book.end(), other.begin(), other.end());
        book.insert(book.end(), prompt.begin(), prompt.end());
        auto e = behind_with(book, answer, 30), twin = chat(book, answer, 30);
        const Draft d = twin->propose(15);
        int steps = 0;
        std::vector<float> s;
        std::vector<int32_t> copy;
        while (steps < 100 && offer(e, 15, nullptr, s, copy) == Offer::kNoCopy) ++steps;
        CHECK(d.n > 1 && copy.size() == static_cast<size_t>(d.n) && std::equal(copy.begin(), copy.end(), d.token), "the same copy after a long prompt");
        const size_t part = ds41::edit_copy::kChatsLearnMost * EditCopy::kPromptShare;
        CHECK(steps == static_cast<int>((book.size() + 30 * EditCopy::kPromptShare - 1) / part), "%d steps for a prompt of %zu tokens", steps, book.size());
    }
    { // copies come from the chat's own text: a chat without the list gets none beside one with it
        auto with = chat(prompt, answer, at), without = chat(other, answer, 12);
        std::vector<float> s1, s2;
        std::vector<int32_t> c1, c2;
        CHECK(offer(with, 15, nullptr, s1, c1) == Offer::kInstead && offer(without, 15, nullptr, s2, c2) == Offer::kNoCopy, "another chat's text");
    }
    { // out of memory in any allocation: the copies end, the drafts of the step stay as they were
        long room = 0;
        for (;; ++room) {
            auto tk = tokenizer(toy);
            tk.text = [](void* c, int32_t id) { const long r = std::exchange(g_room, -1); const auto v = toy_text(c, id); g_room = r; return v; };
            tk.encode = [](void* c, const uint8_t* t, int n, int32_t* out, int cap) {
                const long r = std::exchange(g_room, -1); const int k = toy_encode(c, t, n, out, cap); g_room = r; return k; };
            auto e = std::make_unique<EditCopy>(tk);
            for (size_t i = 0; i < 50; ++i) ds41::edit_copy::commit(e, prompt, answer[i]); // offer() reads all of it
            std::vector<float> s{0.99f, 0.98f, 0.97f};
            std::vector<int32_t> copy;
            g_ran_out = false; g_room = room;
            const Offer o = offer(e, 15, answer.data() + 50, s, copy);
            g_room = -1;
            if (!g_ran_out) { CHECK(o == Offer::kBehind && e, "with enough memory"); break; }
            CHECK(o == Offer::kNoCopy && !e && s.size() == 3 && s[2] == 0.97f, "allocation %ld fails", room);
        }
        CHECK(room > 10, "only %ld allocations", room);
        std::unique_ptr<EditCopy> none;
        std::vector<float> s;
        std::vector<int32_t> copy;
        CHECK(offer(none, 15, nullptr, s, copy) == Offer::kNoCopy, "a chat without an index");
    }
}

// The order of the lines in the step. tests/test_copy_step_host.cpp runs them.
static void test_offer_in_the_step() {
    std::ifstream f("src/engine/12_step_tp4.cuh"), a("src/engine/14_c_api.cuh");
    const std::string s((std::istreambuf_iterator<char>(f)), {}), api((std::istreambuf_iterator<char>(a)), {});
    const auto at = [&](const char* text) { const size_t p = s.find(text); CHECK(p != std::string::npos && s.find(text, p + 1) == std::string::npos, "once: %s", text); return p; };
    const size_t step = at("profiled_budget_step && engine->edit_copy_cfg.several(pre_partition_elig_count);");
    const size_t may = at("sds.offer_copy = edit_copy_chats_step && r.edit_copy && copy_sampler_ok && !is_tp2_probe(sds) &&\n                             (k_slot > 0 || !tp2_gov_step);");
    const size_t look = at("!sds.used_copy_draft && !sds.offer_copy && k_slot > 0 && lookup_step && allow_copy_slot) {");
    const size_t offer = at("const auto offer = ds41::edit_copy::offer(");
    const size_t enter = s.find("cg_surv_probs.push_back(std::move(surv));", offer);
    const size_t plan = at("cg_surv_probs, std::max(max_spec_k_cap, longest_copy), std::min(max_rows_cap, pcfg.max_rows), mean_ctx,");
    const size_t keep = s.find("dec_slots[i].keep_drafts(pruned_ks[i]);", plan);
    const size_t dead = at("if (live < neural) sds.keep_drafts(live);"), split = at("sds.k_neural = sds.neural_drafts();");
    CHECK(step < may && may < look && look < offer && offer < enter && enter < plan && plan < keep && keep < dead && dead < split, "the order of the step");
    CHECK(api.find("if (cfg->rank == 0) eng->edit_copy_cfg = ds41::edit_copy::Config::from_env(") != std::string::npos, "rank 0 drafts for all");
}

static void test_chats_default() {
    using ds41::edit_copy::Config;
    const auto at = [](const char* copy, const char* chats) {
        copy ? setenv("DS41_EDIT_COPY", copy, 1) : unsetenv("DS41_EDIT_COPY");
        chats ? setenv("DS41_EDIT_COPY_CHATS", chats, 1) : unsetenv("DS41_EDIT_COPY_CHATS");
        const Config c = Config::from_env(4);
        unsetenv("DS41_EDIT_COPY"); unsetenv("DS41_EDIT_COPY_CHATS");
        int most = 0;
        for (int n = 0; n <= 64; ++n) if (c.several(n)) { CHECK(n >= 2 && (n == 2 || c.several(n - 1)), "from 2 chats on"); most = n; }
        return most;
    };
    for (const char* off : {static_cast<const char*>(nullptr), "", "0", "1", "-4", "many", "4x"}) CHECK(at(nullptr, off) == 0, "off: %s", off ? off : "unset");
    CHECK(at(nullptr, "2") == 2 && at(nullptr, "8") == 8 && at(nullptr, "40") == 8 && at("6", "4") == 4, "up to this many chats");
    CHECK(at("0", "8") == 0, "DS41_EDIT_COPY=0 switches off both");
}

static void test_default() {
    using ds41::edit_copy::Config;
    const auto at = [](const char* v, int world) {
        v ? setenv("DS41_EDIT_COPY", v, 1) : unsetenv("DS41_EDIT_COPY");
        const int k = Config::from_env(world).max_k;
        unsetenv("DS41_EDIT_COPY");
        return k;
    };
    for (int w = 1; w <= 4; ++w) {
        CHECK(at(nullptr, w) == 15 && at("", w) == at(nullptr, w), "default with %d nodes", w);
        CHECK(at("0", w) == 0 && at("off", w) == 0 && at("-3", w) == 0, "off with %d nodes", w);
        CHECK(at("1", w) == 15 && at("12", w) == 12 && at("99", w) == 15, "on with %d nodes", w);
    }
}

static void test_length() { // each row costs 1 ms, the steps with the drafter make `rate` tokens per ms
    using ds41::edit_copy::best_length;
    const auto len = [](std::initializer_list<float> p, double rate) {
        Draft d;
        for (float x : p) d.p[d.n++] = x;
        return best_length(d, rate, 1.0, 0.0, 0.0, [](int k) { return double(k); });
    };
    CHECK(len({0.9f, 0.9f, 0.9f}, 0.5) == 3, "every token pays");
    CHECK(len({0.9f, 0.9f, 0.1f}, 0.5) == 2, "the third token does not pay");
    CHECK(len({0.9f, 0.1f}, 0.5) == 0 && len({0.9f}, 0.5) == 0, "one token alone");
    CHECK(len({0.3f, 0.3f}, 0.5) == 0, "no token pays");
}

static void test_json_escape() {
    // Raw file in prompt, JSON-escaped string in tool-call answer (\n, \t, \", \\, literal \\n, and numbered gutter).
    const std::string raw_code =
        "def compute(items):\n"
        "    msg = \"hello\\n\" + items[0]\n"
        "    if len(items) > 1:\n"
        "        return msg + \"\\t\" + items[1]\n"
        "    return msg\n";
    const std::string json_val =
        "def compute(items):\\n"
        "    msg = \\\"hello\\\\n\\\" + items[0]\\n"
        "    if len(items) > 1:\\n"
        "        return msg + \\\"\\\\t\\\" + items[1]\\n"
        "    return msg\\n";
    const std::string answer = "{\"tool\":\"edit\",\"new_string\":\"" + json_val + "\"}";

    // 1. Raw prompt -> JSON-escaped tool call: high coverage with json_escape=true, near-zero without.
    {
        Toy toy;
        ds41::edit_copy::Params p_off{}, p_on{};
        p_on.json_escape = true;
        EditCopy e_off(tokenizer(toy), p_off), e_on(tokenizer(toy), p_on);
        const auto pids = toy.encode("<file>\n" + raw_code + "</file>\n");
        const auto aids = toy.encode(answer);
        e_off.store_prompt(pids.data(), pids.size()); e_off.catch_up();
        e_on.store_prompt(pids.data(), pids.size());  e_on.catch_up();
        int steps_off = 0, steps_on = 0, toks = 0, wrong_on = 0;
        const size_t body_start = answer.find("msg = ");
        size_t at = 0;
        for (size_t i = 0; i < aids.size();) {
            const Draft d = e_on.propose(15), again = e_on.propose(15);
            CHECK(same(d, again), "json propose must not mutate state");
            size_t a = 0;
            while (a < static_cast<size_t>(d.n) && i + a < aids.size() && d.token[a] == aids[i + a]) ++a;
            const size_t take = std::min(a + 1, aids.size() - i);
            if (at >= body_start && at < answer.size() - 4) { toks += static_cast<int>(take); ++steps_on; wrong_on += d.n - static_cast<int>(a); }
            for (size_t j = 0; j < take; ++j, ++i) { at += toy.tok[static_cast<size_t>(aids[i])].size(); e_on.append(aids[i]); }
        }
        at = 0;
        for (size_t i = 0; i < aids.size();) {
            const Draft d = e_off.propose(15);
            size_t a = 0;
            while (a < static_cast<size_t>(d.n) && i + a < aids.size() && d.token[a] == aids[i + a]) ++a;
            const size_t take = std::min(a + 1, aids.size() - i);
            if (at >= body_start && at < answer.size() - 4) ++steps_off;
            for (size_t j = 0; j < take; ++j, ++i) { at += toy.tok[static_cast<size_t>(aids[i])].size(); e_off.append(aids[i]); }
        }
        const double cov_on = toks ? 1.0 - double(steps_on) / toks : 0.0;
        const double cov_off = toks ? 1.0 - double(steps_off) / toks : 0.0;
        CHECK(cov_on > 0.80 && cov_on > cov_off + 0.15, "json escape coverage: on=%.2f off=%.2f wrong=%d toks=%d", cov_on, cov_off, wrong_on, toks);
    }

    // 1b. Quote + backslash + tab dense single-line tool edit where raw matching cannot learn one edit rule.
    {
        Toy toy;
        const std::string raw = "fmt = \"a\\tb\\\"c\\\\d\"\nres = \"x\\ny\\\"z\"\n";
        const std::string jv  = "fmt = \\\"a\\\\tb\\\\\\\"c\\\\\\\\d\\\"\\nres = \\\"x\\\\ny\\\\\\\"z\\\"\\n";
        const std::string ans = "{\"old\":\"fmt = \\\"a\\\\tb\\\\\\\"c\\\\\\\\d\\\"\\nres = \\\"x\\\\ny\\\\\\\"z\\\"\\n\"}";
        ds41::edit_copy::Params p_off{}, p_on{};
        p_on.json_escape = true;
        EditCopy e_off(tokenizer(toy), p_off), e_on(tokenizer(toy), p_on);
        const auto pids = toy.encode(raw), aids = toy.encode(ans);
        e_off.store_prompt(pids.data(), pids.size()); e_off.catch_up();
        e_on.store_prompt(pids.data(), pids.size());  e_on.catch_up();
        int s_on = 0, s_off = 0, toks = 0;
        const size_t body = ans.find("fmt");
        for (int which = 0; which < 2; ++which) {
            EditCopy& e = which ? e_on : e_off;
            size_t at = 0;
            for (size_t i = 0; i < aids.size();) {
                const Draft d = e.propose(15);
                size_t a = 0;
                while (a < static_cast<size_t>(d.n) && i + a < aids.size() && d.token[a] == aids[i + a]) ++a;
                const size_t take = std::min(a + 1, aids.size() - i);
                if (at >= body && at < ans.size() - 3) { if (which) { toks += static_cast<int>(take); ++s_on; } else ++s_off; }
                for (size_t j = 0; j < take; ++j, ++i) { at += toy.tok[static_cast<size_t>(aids[i])].size(); e.append(aids[i]); }
            }
        }
        const double cov_on = toks ? 1.0 - double(s_on) / toks : 0.0;
        const double cov_off = toks ? 1.0 - double(s_off) / toks : 0.0;
        CHECK(cov_on >= 0.55 && cov_off == 0.0, "dense escape coverage: on=%.2f off=%.2f toks=%d", cov_on, cov_off, toks);
    }

    // 2. Numbered tool output in prompt + JSON-escaped stripped lines in answer (gutter + json_escape).
    {
        Toy toy;
        const std::string prompt = "<file>\n" + numbered(kCode, 10, "\t", 4, ' ', "\n");
        std::string jans = "{\"new_string\":\"";
        for (const auto& l : kCode) {
            for (const char ch : l) {
                if (ch == '\t') jans += "\\t";
                else if (ch == '"') jans += "\\\"";
                else if (ch == '\\') jans += "\\\\";
                else jans += ch;
            }
            jans += "\\n";
        }
        jans += "\"}";
        ds41::edit_copy::Params p{};
        p.gutter = true;
        p.json_escape = true;
        EditCopy e(tokenizer(toy), p);
        const auto pids = toy.encode(prompt), aids = toy.encode(jans);
        e.store_prompt(pids.data(), pids.size()); e.catch_up();
        int steps = 0, toks = 0;
        size_t at = 0;
        const size_t start = jans.find("    return longer_name");
        for (size_t i = 0; i < aids.size();) {
            const Draft d = e.propose(15);
            size_t a = 0;
            while (a < static_cast<size_t>(d.n) && i + a < aids.size() && d.token[a] == aids[i + a]) ++a;
            const size_t take = std::min(a + 1, aids.size() - i);
            if (at >= start && at < jans.size() - 4) { toks += static_cast<int>(take); ++steps; }
            for (size_t j = 0; j < take; ++j, ++i) { at += toy.tok[static_cast<size_t>(aids[i])].size(); e.append(aids[i]); }
        }
        const double cov = toks ? 1.0 - double(steps) / toks : 0.0;
        CHECK(cov > 0.70, "json + gutter coverage: %.2f (%d toks in %d steps)", cov, toks, steps);
    }

    // 3. Unescaped closing quote stops JSON cursor; DS41_EDIT_COPY_JSON env parsing.
    {
        using ds41::edit_copy::Config;
        unsetenv("DS41_EDIT_COPY_JSON");
        CHECK(!Config::from_env(4).json_escape, "json_escape default off");
        setenv("DS41_EDIT_COPY_JSON", "1", 1);
        CHECK(Config::from_env(4).json_escape, "json_escape=1");
        setenv("DS41_EDIT_COPY_JSON", "0", 1);
        CHECK(!Config::from_env(4).json_escape, "json_escape=0");
        setenv("DS41_EDIT_COPY_JSON", "bogus", 1);
        CHECK(!Config::from_env(4).json_escape, "json_escape bogus stays off");
        unsetenv("DS41_EDIT_COPY_JSON");
    }
}

int main() {
    test_default();
    test_length();
    test_json_escape();
    test_offer();
    test_offer_in_the_step();
    test_chats_default();
    test_without_a_tokenizer();
    test_draft_budget();
    test_out_of_memory();
    test_records(0);
    test_records(3000);
    test_numbered_lines();
    test_line_numbers();
    test_line_numbers_kept();
    test_line_numbers_switch();
    test_long_line();
    test_cut_at_the_limit();
    test_no_start_of_line();
    test_renamed_word();
    test_special_tokens();
    test_first_copy();
    test_disagreement();
    test_end_of_prompt();
    test_end_of_message(Toy::kUser);
    test_end_of_message(0);
    test_special_token_of_another();
    test_special_numbers();
    test_word_like_a_mark();
    for (uint32_t s = 1; s <= 40; ++s) test_slots_and_forks(s);
    for (uint32_t s = 1; s <= 200; ++s) test_random(s);
    std::printf(g_fail ? "%d checks failed\n" : "edit copy: all checks passed\n", g_fail);
    return g_fail ? 1 : 0;
}
