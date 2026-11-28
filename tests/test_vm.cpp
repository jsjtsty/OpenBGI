#include <doctest/doctest.h>

#include <cstring>
#include <limits>
#include <random>

#include "bindings/arc_program_provider.hpp"
#include "support.hpp"
#include "vm/vm.hpp"

using namespace obgi;
using namespace obgi::vm;

namespace {

// Tiny assembler for hand-written test programs.
struct Asm {
    std::vector<std::uint8_t> b;
    Word pos() const { return static_cast<Word>(b.size()); }
    Asm& raw(std::initializer_list<int> bytes) {
        for (int x : bytes) b.push_back(static_cast<std::uint8_t>(x));
        return *this;
    }
    Asm& i8(int v) { return raw({0x00, v}); }
    Asm& i32(Word v) { return raw({0x02, int(v & 255), int((v >> 8) & 255), int((v >> 16) & 255), int(v >> 24)}); }
    Asm& store32() { return raw({0x09, 0x02}); }
    Asm& load32() { return raw({0x08, 0x02}); }
    Asm& sub(int op, int sub) { return raw({op, sub}); }
    Asm& ret() { return raw({0x17}); }
    // Emits `op mode delta16` (branch family) targeting an absolute program offset.
    Asm& branch(int op, int mode, Word target) {
        std::int32_t d = static_cast<std::int32_t>(target) - static_cast<std::int32_t>(pos());
        return raw({op, mode, d & 255, (d >> 8) & 255});
    }
    Asm& set32(Word addr, Word value) { return i32(addr).i32(value).store32(); }
};

std::vector<std::uint8_t> block(const Asm& a) {
    std::vector<std::uint8_t> out = {8, 0, 0, 0};
    Word n = a.pos();
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(n >> (8 * i)));
    out.insert(out.end(), a.b.begin(), a.b.end());
    return out;
}

class MemProvider final : public ProgramProvider {
  public:
    std::map<std::string, std::vector<std::uint8_t>> blocks;
    void put(const std::string& name, const Asm& a) { blocks[name] = block(a); }
    Result<std::vector<std::uint8_t>> load(std::string_view, std::string_view name) override {
        auto it = blocks.find(std::string(name));
        if (it == blocks.end()) return fail(Errc::Io, "missing " + std::string(name));
        return it->second;
    }
};

Word g32(Vm& vm, Word addr) {
    std::uint8_t b[4];
    REQUIRE(vm.global.read(addr, 4, b));
    return load_u32le(b);
}

ThreadConfig small() {
    ThreadConfig c;
    c.stack_size = 0x1000;
    c.program_capacity = 0x10000;
    return c;
}

struct Fixture {
    MemProvider provider;
    SubopRegistry registry;
    Vm vm{provider, registry};
    Fixture() { register_core_subops(registry); }
};

} // namespace

TEST_CASE("unloaded program bytes remain callable until the space is reused") {
    Fixture f;
    Asm root; root.ret();
    Asm first; first.i8(42).ret();
    Asm second; second.i8(7).ret();
    f.provider.put("root", root);
    f.provider.put("first", first);
    f.provider.put("second", second);
    auto thread = f.vm.spawn(small(), "", "root");
    REQUIRE(thread);
    Thread& t = **thread;
    auto start = f.vm.load_module(t, "", "first");
    REQUIRE(start);
    REQUIRE(f.vm.unload_module(t));
    t.ip = *start;
    REQUIRE(f.vm.step(t));
    CHECK(t.expr[t.depth - 1] == 42);
    auto reused = f.vm.load_module(t, "", "second");
    REQUIRE(reused);
    CHECK(*reused == *start);
    t.ip = *reused;
    REQUIRE(f.vm.step(t));
    CHECK(t.expr[t.depth - 1] == 7);
}

TEST_CASE("child threads share memory and reserve reusable parent regions") {
    Fixture f;
    Asm root; root.i8(0).ret();
    f.provider.put("root", root);
    auto result = f.vm.spawn(small(), "", "root");
    REQUIRE(result);
    Thread& parent = **result;
    auto made = f.vm.spawn_child(parent, 16, 0x100, 0x100, 1);
    REQUIRE(made);
    Thread& child = **made;
    CHECK(child.program_base == 0xff00);
    CHECK(child.stack_base == 0xf00);
    CHECK(child.sp == child.stack_base);
    Ctx child_ctx(f.vm, child);
    CHECK(child_ctx.read(make_addr(Tag::Program, 1), 1, false) == 0);
    child_ctx.read(make_addr(Tag::Stack, child.stack_limit), 1, false);
    CHECK_FALSE(child_ctx.ok());
    Ctx parent_ctx(f.vm, parent);
    parent_ctx.set_sp(child.stack_base + 1);
    CHECK_FALSE(parent_ctx.ok());
    child.program()[1] = 0x42;
    CHECK(parent.program()[1] == 0x42);
    child.stack()[child.stack_base] = 0x73;
    CHECK(parent.stack()[child.stack_base] == 0x73);
    auto nested = f.vm.spawn_child(child, 8, 0x20, 0x20, 1);
    REQUIRE(nested);
    CHECK((*nested)->program_base == 0xffe0);
    CHECK((*nested)->stack_base == 0xfe0);
    child.dead = true;
    f.vm.collect_dead();
    CHECK(parent.program_children.size() == 1);
    (*nested)->dead = true;
    f.vm.collect_dead();
    f.vm.collect_dead();
    CHECK(parent.program_children.empty());
    auto again = f.vm.spawn_child(parent, 16, 0x100, 0x100, 1);
    REQUIRE(again);
    CHECK((*again)->program_base == 0xff00);
}

TEST_CASE("81:44 creates a child with its own execution state") {
    Fixture f;
    Asm root;
    root.i8(8).i32(0x100).i32(0x100).i8(1).sub(0x81, 0x44).ret();
    f.provider.put("root", root);
    auto made = f.vm.spawn(small(), "", "root");
    REQUIRE(made);
    Thread& parent = **made;
    for (int i = 0; i < 5; ++i) REQUIRE(f.vm.step(parent));
    REQUIRE(parent.depth == 1);
    Thread* child = f.vm.find(parent.expr[0]);
    REQUIRE(child != nullptr);
    CHECK(child->ip == 1);
    CHECK(child->parent_id == parent.id);
    CHECK(child->address_space == parent.address_space);
    CHECK(child->expr.size() == 8);
    CHECK(child->depth == 0);
}

TEST_CASE("script heap allocations can extend beyond the first address segment") {
    Fixture f;
    Thread t;
    Ctx c(f.vm, t);
    auto first = f.vm.allocator.allocate(f.vm.heap, 16 * 1024 * 1024);
    auto second = f.vm.allocator.allocate(f.vm.heap, 16 * 1024 * 1024);
    auto third = f.vm.allocator.allocate(f.vm.heap, 59375268);
    REQUIRE(first); REQUIRE(second); REQUIRE(third);
    const Word addr = kHeapBase + *third;
    c.write(addr + 40 * 1024 * 1024, 0x12345678, 4);
    CHECK(c.ok());
    CHECK(c.read(addr + 40 * 1024 * 1024, 4, false) == 0x12345678);
    CHECK(f.vm.allocator.release(f.vm.heap, *third));
    CHECK(c.read(addr + 40 * 1024 * 1024, 4, false) == 0);
}

TEST_CASE("vm segment demand-zero, bounds and mapping ownership") {
    constexpr Word size = Word{1} << kTagShift;
    PagedSegment segment;
    std::array<std::uint8_t, 8> bytes;
    bytes.fill(0xff);
    REQUIRE(segment.read(size - 8, bytes.size(), bytes.data()));
    CHECK(bytes == std::array<std::uint8_t, 8>{});
    CHECK(segment.read(size, 0, nullptr));
    CHECK(segment.write(size, 0, nullptr));
    CHECK_FALSE(segment.read(size, 1, bytes.data()));
    CHECK_FALSE(segment.write(size - 1, 2, bytes.data()));
    CHECK_FALSE(segment.read(1, std::numeric_limits<std::size_t>::max(), bytes.data()));
    CHECK_FALSE(segment.write(1, std::numeric_limits<std::size_t>::max(), bytes.data()));
    CHECK_FALSE(segment.read(std::numeric_limits<Word>::max(), 0, nullptr));
    // Invalid zero ranges are harmless; oversized valid ones are clipped.
    segment.zero(std::numeric_limits<Word>::max(), 100);
    bytes.fill(0xa5);
    REQUIRE(segment.write(size - 8, bytes.size(), bytes.data()));
    REQUIRE(segment.read(0, bytes.size(), bytes.data()));
    CHECK(bytes == std::array<std::uint8_t, 8>{});
    PagedSegment moved = std::move(segment);
    REQUIRE(moved.read(size - 8, bytes.size(), bytes.data()));
    CHECK(bytes[0] == 0xa5);
    REQUIRE(segment.read(size - 8, bytes.size(), bytes.data()));
    CHECK(bytes[0] == 0);
    REQUIRE(segment.write(0, 1, bytes.data()));
    segment = std::move(moved); // also releases the destination's old mapping
    segment.zero(size - 4, std::numeric_limits<std::size_t>::max());
    REQUIRE(segment.read(size - 8, bytes.size(), bytes.data()));
    CHECK(bytes[3] == 0xa5);
    CHECK(bytes[4] == 0);
    segment.clear();
    segment.clear();
    REQUIRE(segment.read(size - 8, bytes.size(), bytes.data()));
    CHECK(bytes == std::array<std::uint8_t, 8>{});
    bytes.fill(0x42);
    REQUIRE(segment.write(4094, bytes.size(), bytes.data()));
    segment.zero(0, size);
    REQUIRE(segment.read(4094, bytes.size(), bytes.data()));
    CHECK(bytes == std::array<std::uint8_t, 8>{});
}

TEST_CASE("vm segment partial zero preserves neighboring allocations across host pages") {
    PagedSegment segment;
    std::vector<std::uint8_t> expected(1024 * 1024, 0xa5), actual(expected.size());
    REQUIRE(segment.write(0, expected.size(), expected.data()));
    const auto check_zero = [&](Word off, std::size_t n) {
        segment.zero(off, n);
        std::fill_n(expected.begin() + off, n, std::uint8_t{0});
        REQUIRE(segment.read(0, actual.size(), actual.data()));
        CHECK(actual == expected);
    };
    check_zero(4095, 2);         // cross the former software page boundary
    check_zero(16383, 2);        // cross an Apple Silicon page boundary
    check_zero(32769, 65536);    // partial ends with complete host pages inside
    check_zero(0, 32768);        // aligned complete pages
    check_zero(32769, 655360);   // large range also exercises OS reclamation hints
    // Write into discarded pages, then verify adjacent bytes again.
    const std::uint8_t value = 0x78;
    REQUIRE(segment.write(49152, 1, &value));
    expected[49152] = value;
    REQUIRE(segment.read(0, actual.size(), actual.data()));
    CHECK(actual == expected);
}

TEST_CASE("vm segment mixed writes and frees match a flat memory model") {
    PagedSegment segment;
    std::vector<std::uint8_t> expected(128 * 1024), actual(expected.size());
    std::mt19937 rng(0x50414745);
    for (unsigned i = 0; i < 300; ++i) {
        const auto off = static_cast<Word>(rng() % expected.size());
        const std::size_t n = std::min<std::size_t>(rng() % 65537, expected.size() - off);
        if (i % 3 == 0) {
            segment.zero(off, n);
            std::fill_n(expected.begin() + off, n, std::uint8_t{0});
        } else {
            std::vector<std::uint8_t> data(n, static_cast<std::uint8_t>(rng()));
            REQUIRE(segment.write(off, n, data.data()));
            std::copy(data.begin(), data.end(), expected.begin() + off);
        }
        REQUIRE(segment.read(0, actual.size(), actual.data()));
        REQUIRE(actual == expected);
    }
}

TEST_CASE("vm arithmetic and store") {
    Fixture f;
    f.provider.put("main", Asm().i32(0x100).i8(6).i8(7).raw({0x22}).store32().ret());
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    auto st = f.vm.run_frame(0);
    REQUIRE(st.has_value());
    CHECK(*st == FrameStatus::AllThreadsDead);
    CHECK(g32(f.vm, 0x100) == 42);
}

TEST_CASE("vm multi and fixed immediate pushes") {
    Fixture f;
    Thread t;
    t.expr.resize(16);
    t.program() = {0x03, 0x02, 0x00, 0x7e, 0x80, 0x01, // three SLEB values: 0, -2, 128
                 0x03, 0x80, 0x80,                   // signed 8-bit -128
                 0x03, 0x81, 0x00, 0x80,             // signed 16-bit -32768
                 0x03, 0x82, 0x78, 0x56, 0x34, 0x12,
                 0x03, 0x83, 0xef, 0xcd, 0xab, 0x89, 0x11, 0x22, 0x33, 0x44,
                 0x03, 0x84}; // reserved mode consumes only the mode byte
    for (int i = 0; i < 6; ++i) REQUIRE(f.vm.step(t).has_value());
    CHECK(t.ip == t.program().size());
    REQUIRE(t.depth == 7);
    CHECK(t.expr[0] == 0);
    CHECK(t.expr[1] == 0xfffffffeu);
    CHECK(t.expr[2] == 128);
    CHECK(t.expr[3] == 0xffffff80u);
    CHECK(t.expr[4] == 0xffff8000u);
    CHECK(t.expr[5] == 0x12345678u);
    CHECK(t.expr[6] == 0x89abcdefu);
}

TEST_CASE("vm packed immediate store") {
    Fixture f;
    Asm a;
    a.i32(0x100).raw({0x0d, 0x06}); // 32-bit 1
    a.i32(0x104).raw({0x0d, 0x79}); // 16-bit -2
    a.i32(0x106).raw({0x0d, 0x80, 0x04}); // 8-bit 128, multi-byte encoding
    a.i32(0x107).raw({0x0d, 0x07}); // width code 3 falls back to 8-bit
    a.ret();
    f.provider.put("main", a);
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(g32(f.vm, 0x100) == 1);
    CHECK(g32(f.vm, 0x104) == 0x0180fffeu);
}

TEST_CASE("vm stack-relative packed immediate store") {
    Fixture f;
    Thread t;
    t.stack().resize(0x6000, 0xcc);
    t.expr.resize(8);
    t.expr[0] = 0x12345678;
    t.depth = 1;
    t.sp = 0x5000;
    t.program() = {0x0e, 0x10, 0x40, 0x79,       // [sp-0x4010] = -2, 16-bit
                 0x0e, 0x08, 0x00, 0x80, 0x04, // [sp-8] = 128, 8-bit
                 0x0e, 0x04, 0x00, 0x06,       // [sp-4] = 1, 32-bit
                 0x0e, 0x01, 0x00, 0x07};      // [sp-1] = 1, width code 3
    for (int i = 0; i < 4; ++i) REQUIRE(f.vm.step(t).has_value());
    CHECK(t.stack()[0x0ff0] == 0xfe);
    CHECK(t.stack()[0x0ff1] == 0xff);
    CHECK(t.stack()[0x4ff0] == 0xcc); // displacement uses all 16 bits
    CHECK(t.stack()[0x4ff8] == 0x80);
    CHECK(load_u32le(t.stack().data() + 0x4ffc) == 0x01000001u);
    CHECK(t.ip == t.program().size());
    CHECK(t.depth == 1);
    CHECK(t.expr[0] == 0x12345678);
}

TEST_CASE("vm relative jump uses the opcode address") {
    Fixture f;
    Thread t;
    t.expr.resize(4);
    t.program() = {0x13, 0x05, 0x00, 0, 0, 0x13, 0xfb, 0xff};
    REQUIRE(f.vm.step(t).has_value());
    CHECK(t.ip == 5);
    REQUIRE(f.vm.step(t).has_value());
    CHECK(t.ip == 0);
    CHECK(t.depth == 0);
}

TEST_CASE("vm push several stack-relative values") {
    Fixture f;
    Thread t;
    t.stack().resize(0x100);
    t.expr.resize(8);
    t.sp = 0x100;
    t.stack()[0xfc] = 0x80;
    t.stack()[0xfa] = 0xfe; t.stack()[0xfb] = 0xff;
    t.stack()[0xf8] = 0x34; t.stack()[0xf9] = 0x12;
    t.program() = {0xe3, 0x02, 0x04, 0x00, 0x06, 0x40, 0x08, 0x80};
    REQUIRE(f.vm.step(t).has_value());
    REQUIRE(t.depth == 3);
    CHECK(t.expr[0] == 0xffffff80u);
    CHECK(t.expr[1] == 0xfffffffeu);
    CHECK(t.expr[2] == 0xfffe1234u);
    CHECK(t.ip == t.program().size());
}

TEST_CASE("vm load through local address plus packed displacement") {
    Fixture f;
    Thread t;
    t.stack().resize(0x100);
    t.expr.resize(8);
    t.sp = 0x100;
    t.stack()[0xfc] = 0x00; t.stack()[0xfd] = 0x01; // 32-bit base = 0x100
    const std::uint8_t values[] = {0x80, 0xfe, 0xff};
    REQUIRE(f.vm.global.write(0xfe, sizeof values, values));
    t.program() = {0xe4, 0x04, 0x80, 0x78, // signed 8-bit [0x100 - 2]
                 0xe4, 0x04, 0x80, 0x7d}; // signed 16-bit [0x100 - 1]
    REQUIRE(f.vm.step(t).has_value());
    REQUIRE(f.vm.step(t).has_value());
    REQUIRE(t.depth == 2);
    CHECK(t.expr[0] == 0xffffff80u);
    CHECK(t.expr[1] == 0xfffffffeu);
    CHECK(t.ip == t.program().size());
}

TEST_CASE("vm load through base plus scaled local") {
    Fixture f;
    Thread t;
    t.stack().resize(0x100);
    t.expr.resize(8);
    t.sp = 0x100;
    t.stack()[0xfc] = 0xfe; // signed index -2
    const std::uint8_t value[] = {0x34, 0x80};
    REQUIRE(f.vm.global.write(0xf8, sizeof value, value));
    t.expr[0] = 0x100; t.depth = 1;
    t.program() = {0xe5, 0x04, 0x00, 0x11}; // [base + (-2)*4], signed 16-bit
    REQUIRE(f.vm.step(t).has_value());
    CHECK(t.depth == 1);
    CHECK(t.expr[0] == 0xffff8034u);
    CHECK(t.ip == t.program().size());
}

TEST_CASE("vm store base plus scaled local") {
    Fixture f;
    Thread t;
    t.stack().resize(0x100);
    t.expr.resize(8);
    t.sp = 0x100;
    t.stack()[0xfe] = 0xfe; t.stack()[0xff] = 0xff; // signed index -2
    t.expr[0] = 0x100; t.expr[1] = 0x1000; t.depth = 2;
    t.program() = {0xe7, 0x02, 0x40, 0x12}; // store 0x1000 + (-2)*4 as a dword
    REQUIRE(f.vm.step(t).has_value());
    CHECK(g32(f.vm, 0x100) == 0xff8);
    CHECK(t.depth == 0);
    CHECK(t.ip == t.program().size());
}

TEST_CASE("vm store local plus packed immediate") {
    Fixture f;
    Thread t;
    t.stack().resize(0x100);
    t.expr.resize(8);
    t.sp = 0x100;
    t.stack()[0xfc] = 0xfb; // signed 8-bit -5
    t.stack()[0xfa] = 0; t.stack()[0xfb] = 0x80; // signed 16-bit -32768
    for (unsigned i = 0xf0; i < 0xf4; ++i) t.stack()[i] = 0xff;
    t.program() = {0xe6, 0x04, 0x00, 0x0e, // 32-bit destination: -5 + 3
                 0xe6, 0x06, 0x40, 0x75, // 16-bit destination: -32768 - 3
                 0xe6, 0x10, 0x80, 0x06}; // 32-bit destination: 0xffffffff + 1
    t.expr[0] = 0x100; t.depth = 1;
    REQUIRE(f.vm.step(t).has_value());
    t.expr[0] = 0x104; t.depth = 1;
    REQUIRE(f.vm.step(t).has_value());
    t.expr[0] = 0x108; t.depth = 1;
    REQUIRE(f.vm.step(t).has_value());
    CHECK(g32(f.vm, 0x100) == 0xfffffffeu);
    CHECK(g32(f.vm, 0x104) == 0x7ffdu);
    CHECK(g32(f.vm, 0x108) == 0);
    CHECK(t.depth == 0);
    CHECK(t.ip == t.program().size());
}

TEST_CASE("vm signed ops, division by zero and shifts") {
    Fixture f;
    Asm a;
    a.set32(0x100, 0); // placeholder so addresses are mapped
    a.i32(0x104).i8(-7).i8(2).raw({0x23}).store32();           // -7 / 2 = -3 (truncating)
    a.i32(0x108).i8(-7).i8(2).raw({0x24}).store32();           // -7 % 2 = -1
    a.i32(0x10c).i8(5).i8(0).raw({0x23}).store32();            // x / 0 = -1
    a.i32(0x110).i8(-16).i8(2).raw({0x2b}).store32();          // arithmetic shift right
    a.i32(0x114).i8(-16).i8(28).raw({0x2a}).store32();         // logical shift right
    a.ret();
    f.provider.put("main", a);
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(static_cast<std::int32_t>(g32(f.vm, 0x104)) == -3);
    CHECK(static_cast<std::int32_t>(g32(f.vm, 0x108)) == -1);
    CHECK(g32(f.vm, 0x10c) == 0xffffffffu);
    CHECK(static_cast<std::int32_t>(g32(f.vm, 0x110)) == -4);
    CHECK(g32(f.vm, 0x114) == 0xf);
}

TEST_CASE("vm loop with compare-branch") {
    Fixture f;
    Asm a;
    a.set32(0x200, 0);
    Word top = a.pos();
    a.i32(0x200).i32(0x200).load32().i8(1).raw({0x20}).raw({0x09, 0x02}); // [0x200] += 1, keep value
    a.i8(5);
    a.branch(0x3b, 0x81, top); // loop while value != 5
    a.ret();
    f.provider.put("main", a);
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(g32(f.vm, 0x200) == 5);
}

TEST_CASE("vm 37 compares a stack value with a signed immediate and branches") {
    struct Case { Word value; std::uint8_t mode, immediate; bool taken; };
    const Case cases[] = {
        {5, 0x80, 5, true}, {5, 0x00, 5, false},
        {5, 0x81, 5, false}, {5, 0x01, 5, true},
        {Word(-2), 0x82, 0x7f, true}, {Word(-2), 0x83, 0x7e, true},
        {Word(-2), 0x84, 0x7f, false}, {Word(-2), 0x85, 0x7f, false},
        {2, 0x86, 1, false}, {2, 0x87, 1, true},
        {0, 0x88, 1, false}, {0, 0x89, 1, true},
        {1, 0x8f, 1, false}, {1, 0x0f, 1, true},
    };
    for (const auto& test : cases) {
        Fixture f;
        Thread t;
        t.expr = {test.value, 0}; t.depth = 1;
        t.program() = {0, 0, 0x37, test.mode, 8, 0, test.immediate, 0, 0, 0, 0};
        t.ip = 2;
        REQUIRE(f.vm.step(t));
        CHECK(t.depth == 0);
        CHECK(t.ip == (test.taken ? 10 : 7));
    }
    // The startup instruction uses a multi-byte immediate and jumps relative to its opcode.
    Fixture f;
    Thread t;
    t.expr = {0x129a0a, 0}; t.depth = 1;
    t.program() = {0x37, 0x04, 0x0f, 0, 0x80, 0x80, 0x80, 0x01};
    REQUIRE(f.vm.step(t));
    CHECK(t.ip == 15);
    CHECK(t.depth == 0);
}

TEST_CASE("vm immediate comparison and arithmetic stores") {
    Fixture f;
    Thread t;
    t.expr.resize(8);
    t.program() = {0x36, 6, 3,             // 6 & 3 = 2 (not booleanized)
                 0x3f, 0x83, 8,          // signed division, 32-bit output
                 0x3e, 0x61,             // comparison !=, 16-bit output
                 0x3f, 0x03, 0};         // division by zero, 8-bit output
    t.expr[0] = 6; t.depth = 1;
    REQUIRE(f.vm.step(t)); CHECK(t.depth == 1); CHECK(t.expr[0] == 2);
    t.depth = 0; t.expr[0] = 0x100; t.expr[1] = 0x7fffffff; t.depth = 2;
    REQUIRE(f.vm.step(t)); CHECK(t.depth == 0); CHECK(g32(f.vm, 0x100) == 0x0fffffffu);
    t.expr[0] = 0x104; t.expr[1] = 7; t.expr[2] = 9; t.depth = 3;
    REQUIRE(f.vm.step(t)); CHECK(t.depth == 0); CHECK(g32(f.vm, 0x104) == 1);
    t.expr[0] = 0x108; t.expr[1] = 7; t.depth = 2;
    REQUIRE(f.vm.step(t)); CHECK(t.depth == 0); CHECK(g32(f.vm, 0x108) == 0);
}

TEST_CASE("vm call and return use the data stack") {
    Fixture f;
    Asm a;
    a.i32(0x300);
    Word call_site = a.pos();
    a.raw({0x06, 0, 0}); // push address of the function (patched below)
    a.raw({0x16});       // call
    a.store32().ret();
    Word func = a.pos();
    a.i8(42).ret();
    std::int32_t d = static_cast<std::int32_t>(func) - static_cast<std::int32_t>(call_site);
    a.b[call_site + 1] = static_cast<std::uint8_t>(d);
    a.b[call_site + 2] = static_cast<std::uint8_t>(d >> 8);
    f.provider.put("main", a);
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(g32(f.vm, 0x300) == 42);
}

TEST_CASE("vm EE relative call returns after its operand") {
    Fixture f;
    Thread t;
    t.expr.resize(8); t.stack().resize(32);
    t.program() = {0, 0xee, 5, 0, 0, 0, 0x17};
    t.ip = 1;
    REQUIRE(f.vm.step(t));
    CHECK(t.ip == 6); CHECK(t.sp == 4); REQUIRE(t.calls.size() == 1);
    REQUIRE(f.vm.step(t));
    CHECK(t.ip == 4); CHECK(t.sp == 0); CHECK(t.calls.empty());
}

TEST_CASE("vm EC copies an immediate length including overlapping regions") {
    Fixture f;
    Thread t;
    t.expr = {0x102, 0x100}; t.depth = 2;
    t.program() = {0xec, 4};
    const std::uint8_t source[] = {1, 2, 3, 4, 5, 6};
    REQUIRE(f.vm.global.write(0x100, sizeof source, source));
    REQUIRE(f.vm.step(t));
    std::uint8_t result[6]{};
    REQUIRE(f.vm.global.read(0x100, sizeof result, result));
    const std::vector<std::uint8_t> expected{1, 2, 1, 2, 3, 4};
    CHECK(std::vector<std::uint8_t>(result, result + 6) == expected);
    CHECK(t.depth == 0); CHECK(t.ip == 2);
}

TEST_CASE("vm ED copies an immediate length from the data stack") {
    Fixture f;
    Thread t;
    t.expr = {0x100}; t.depth = 1; t.stack().resize(32); t.sp = 16;
    t.stack()[12] = 0xaa; t.stack()[13] = 0xbb; t.stack()[14] = 0xcc;
    t.program() = {0xed, 4, 0, 3};
    REQUIRE(f.vm.step(t));
    CHECK(g32(f.vm, 0x100) == 0xccbbaa);
    CHECK(t.depth == 0); CHECK(t.ip == 4);
}

TEST_CASE("vm EF calls a target loaded through a packed address") {
    Fixture f;
    Thread t;
    t.expr.resize(8); t.stack().resize(32);
    t.program() = {0, 0xef, 0x00, 0x01, 0, 0x80, 0, 0x17};
    t.ip = 1;
    const std::uint8_t target[] = {7, 0, 0, 0};
    REQUIRE(f.vm.global.write(0x100, sizeof target, target));
    REQUIRE(f.vm.step(t)); CHECK(t.ip == 7); CHECK(t.sp == 4);
    REQUIRE(f.vm.step(t)); CHECK(t.ip == 6); CHECK(t.sp == 0);
}

TEST_CASE("scheduler: yield hands over to the next thread, new frame resumes") {
    Fixture f;
    f.provider.put("a", Asm().set32(0x400, 1).sub(0x80, 0x5f).set32(0x404, 1).ret());
    Asm b;
    b.i32(0x408).i32(0x400).load32().store32();
    b.i32(0x40c).i32(0x404).load32().store32().ret();
    f.provider.put("b", b);
    REQUIRE(f.vm.spawn(small(), "x.arc", "a"));
    REQUIRE(f.vm.spawn(small(), "x.arc", "b"));
    auto st = f.vm.run_frame(0);
    REQUIRE(st.has_value());
    CHECK(*st == FrameStatus::Ok);
    CHECK(g32(f.vm, 0x408) == 1); // b ran after a's first part
    CHECK(g32(f.vm, 0x40c) == 0); // but before a's second part
    st = f.vm.run_frame(16);
    REQUIRE(st.has_value());
    CHECK(*st == FrameStatus::AllThreadsDead);
    CHECK(g32(f.vm, 0x404) == 1);
}

TEST_CASE("scheduler: paced yield follows presentation cadence without delaying other threads") {
    Fixture f;
    f.provider.put("manager", Asm().sub(0x80, 0x5f).set32(0x400, 1).sub(0x80, 0x5f)
        .set32(0x404, 1).sub(0x80, 0x5f).set32(0x408, 1).ret());
    f.provider.put("other", Asm().sub(0x80, 0x5f).set32(0x40c, 1).ret());
    f.vm.yield_interval = [](const Thread& t) { return t.modules.front().name == "manager" ? 16667u : 0u; };
    REQUIRE(f.vm.spawn(small(), "x.arc", "manager"));
    REQUIRE(f.vm.spawn(small(), "x.arc", "other"));
    REQUIRE(f.vm.run_frame(0));
    REQUIRE(f.vm.run_frame(1));
    CHECK(g32(f.vm, 0x400) == 0);
    CHECK(g32(f.vm, 0x40c) == 1);
    REQUIRE(f.vm.run_frame(16));
    CHECK(g32(f.vm, 0x400) == 0);
    REQUIRE(f.vm.run_frame(17));
    CHECK(g32(f.vm, 0x400) == 1);
    REQUIRE(f.vm.run_frame(33));
    CHECK(g32(f.vm, 0x404) == 0);
    REQUIRE(f.vm.run_frame(34));
    CHECK(g32(f.vm, 0x404) == 1);
    REQUIRE(f.vm.run_frame(50));
    CHECK(g32(f.vm, 0x408) == 0);
    REQUIRE(f.vm.run_frame(51));
    CHECK(g32(f.vm, 0x408) == 1);
}

TEST_CASE("scheduler: a paced animation manager avoids repeated scans between 60 Hz frames") {
    Fixture f;
    const auto loop = Asm().sub(0x80, 0x5f).raw({0x13, 0xfe, 0xff});
    f.provider.put("manager", loop);
    f.provider.put("other", loop);
    f.vm.yield_interval = [](const Thread& t) { return t.modules.front().name == "manager" ? 16667u : 0u; };
    std::array<unsigned, 3> yields{};
    f.vm.trace = [&](const Thread& t, std::uint16_t op, const std::vector<Word>&) {
        if (op == 0x805f && t.id < yields.size()) ++yields[t.id];
    };
    REQUIRE(f.vm.spawn(small(), "x.arc", "manager"));
    REQUIRE(f.vm.spawn(small(), "x.arc", "other"));
    for (int ms = 0; ms < 1000; ++ms) REQUIRE(f.vm.run_frame(ms));
    CHECK(yields[1] == 60);
    CHECK(yields[2] == 1000);
}

TEST_CASE("scheduler: paced yield adapts when the refresh interval changes") {
    Fixture f;
    f.provider.put("manager", Asm().sub(0x80, 0x5f).set32(0x400, 1).ret());
    std::uint32_t interval = 16667;
    f.vm.yield_interval = [&](const Thread&) { return interval; };
    REQUIRE(f.vm.spawn(small(), "x.arc", "manager"));
    REQUIRE(f.vm.run_frame(0));
    interval = 8334;
    REQUIRE(f.vm.run_frame(8));
    CHECK(g32(f.vm, 0x400) == 0);
    REQUIRE(f.vm.run_frame(9));
    CHECK(g32(f.vm, 0x400) == 1);
}

TEST_CASE("scheduler: an explicit switch wakes a paced thread immediately") {
    Fixture f;
    f.provider.put("manager", Asm().sub(0x80, 0x5f).set32(0x400, 1).ret());
    f.provider.put("switcher", Asm().sub(0x80, 0x5f).i8(1).sub(0x80, 0x5e).ret());
    f.vm.yield_interval = [](const Thread& t) { return t.modules.front().name == "manager" ? 16667u : 0u; };
    REQUIRE(f.vm.spawn(small(), "x.arc", "manager"));
    REQUIRE(f.vm.spawn(small(), "x.arc", "switcher"));
    REQUIRE(f.vm.run_frame(0));
    REQUIRE(f.vm.run_frame(1));
    CHECK(g32(f.vm, 0x400) == 1);
}

TEST_CASE("scheduler: a message wakes a paced thread immediately") {
    Fixture f;
    f.provider.put("manager", Asm().sub(0x80, 0x5f).i32(0x500).sub(0x80, 0x49).ret());
    f.vm.yield_interval = [](const Thread&) { return 16667u; };
    auto thread = f.vm.spawn(small(), "x.arc", "manager"); REQUIRE(thread);
    REQUIRE(f.vm.run_frame(0));
    const auto id = (*thread)->id;
    (*thread)->queue.push_back(77);
    REQUIRE(f.vm.run_frame(1));
    CHECK(g32(f.vm, 0x500) == 77);
    CHECK(f.vm.find(id) == nullptr);
}

TEST_CASE("thread messages") {
    Fixture f;
    f.provider.put("a", Asm().i8(2).i8(77).sub(0x80, 0x48).ret()); // send 77 to thread 2 (ids start at 1)
    f.provider.put("b", Asm().i32(0x500).sub(0x80, 0x49).ret());   // receive into [0x500]
    REQUIRE(f.vm.spawn(small(), "x.arc", "a"));
    REQUIRE(f.vm.spawn(small(), "x.arc", "b"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(g32(f.vm, 0x500) == 77);
    CHECK(f.vm.find(1) == nullptr); // thread 1 finished
}

TEST_CASE("message batches take the buffer address from the top of the stack") {
    Fixture f;
    // thread 1 sends two words to thread 2 (80:4A pops array, count, thread); thread 2 receives them (80:4B pops buffer, then limit)
    Asm a;
    a.set32(0x700, 5).set32(0x704, 6);
    a.i8(2).i8(2).i32(0x700).sub(0x80, 0x4a).ret();
    f.provider.put("a", a);
    f.provider.put("b", Asm().i8(8).i32(0x800).sub(0x80, 0x4b).i32(0x810).i32(0).store32().ret()); // [0x810] stays as a marker
    REQUIRE(f.vm.spawn(small(), "x.arc", "a"));
    REQUIRE(f.vm.spawn(small(), "x.arc", "b"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(g32(f.vm, 0x800) == 5);
    CHECK(g32(f.vm, 0x804) == 6);
}

TEST_CASE("unloading a program block counts the blocks left, not the first one") {
    Fixture f;
    f.provider.put("lib", Asm().ret());
    f.provider.put("main", Asm().i32(0x300).i32(0x310).sub(0x80, 0x40).i8(0).sub(0x80, 0x41).sub(0x80, 0x5f).ret());
    f.provider.put("lib", Asm().ret());
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    Thread* t = f.vm.find(1);
    REQUIRE(t != nullptr);
    f.vm.global.write(0x300, 4, reinterpret_cast<const std::uint8_t*>("x.arc"));
    f.vm.global.write(0x310, 4, reinterpret_cast<const std::uint8_t*>("lib"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(t->modules.size() == 1); // loaded and unloaded again; only the first block is left
}

TEST_CASE("script global memory does not exist before it is allocated when the host asks for that") {
    Fixture f;
    f.vm.global_ready = false;
    f.provider.put("main", Asm().set32(0x500, 9).i32(0x500).load32().i32(0x504).i32(0).store32().ret());
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    REQUIRE(f.vm.run_frame(0).has_value());
    f.vm.global_ready = true;
    CHECK(g32(f.vm, 0x500) == 0); // the write was lost
}

TEST_CASE("deadline wait resumes on the virtual clock") {
    Fixture f;
    Asm a;
    a.i8(50).sub(0x80, 0x58);
    Word wait = a.pos();
    a.sub(0x80, 0x5a);
    a.branch(0x15, 0x08, wait); // while remaining != 0
    a.set32(0x600, 1).ret();
    f.provider.put("main", a);
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(g32(f.vm, 0x600) == 0);
    REQUIRE(f.vm.run_frame(20).has_value());
    CHECK(g32(f.vm, 0x600) == 0);
    auto st = f.vm.run_frame(60);
    REQUIRE(st.has_value());
    CHECK(*st == FrameStatus::AllThreadsDead);
    CHECK(g32(f.vm, 0x600) == 1);
}

TEST_CASE("unimplemented sub-opcodes are hard errors") {
    Fixture f;
    f.provider.put("main", Asm().sub(0x80, 0xfd).ret());
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    auto st = f.vm.run_frame(0);
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().message.find("80:FD") != std::string::npos);
}

TEST_CASE("registry checks the declared stack effect") {
    Fixture f;
    f.registry.add({0x9099, "liar", 0, 1, [](Ctx&) { return 0; }});
    f.provider.put("main", Asm().sub(0x90, 0x99).ret());
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    auto st = f.vm.run_frame(0);
    REQUIRE_FALSE(st.has_value());
    CHECK(st.error().message.find("registry says") != std::string::npos);
}

TEST_CASE("the expression stack is a ring; memory faults are reported") {
    Fixture f;
    f.provider.put("a", Asm().raw({0x20}).ret()); // add with an empty stack: pops wrap round, as in the original
    REQUIRE(f.vm.spawn(small(), "x.arc", "a"));
    CHECK(f.vm.run_frame(0).has_value());

    // pushing more than the stack holds wraps instead of failing
    Fixture w;
    Asm many;
    for (int i = 0; i < 0x1000 + 10; ++i) many.i8(1);
    w.provider.put("a", many.ret());
    ThreadConfig cfg = small();
    cfg.expr_slots = 16;
    REQUIRE(w.vm.spawn(cfg, "x.arc", "a"));
    CHECK(w.vm.run_frame(0).has_value());

    Fixture g;
    g.provider.put("a", Asm().i32(make_addr(Tag::Stack, 0x2000)).raw({0x08, 0x02}).ret());
    REQUIRE(g.vm.spawn(small(), "x.arc", "a")); // stack is only 0x1000 bytes
    CHECK_FALSE(g.vm.run_frame(0).has_value());
}

TEST_CASE("boot: autoload ipl loads system ipl, then stops at the first unimplemented sub-opcode" * doctest::test_suite("game")) {
    REQUIRE(std::filesystem::exists(obgi_test::game_dir()));
    ArcProgramProvider provider(obgi_test::game_dir());
    SubopRegistry registry;
    register_core_subops(registry);
    Vm vm(provider, registry);
    auto t = vm.spawn(ThreadConfig{}, "autoload.arc", "ipl._bp");
    REQUIRE_MESSAGE(t.has_value(), std::string(t ? "" : t.error().message));
    auto st = vm.run_frame(0);
    REQUIRE_FALSE(st.has_value());
    // The research trace shows 80:40 loading system.arc/ipl._bp, then the first unimplemented one is 80:FD.
    CHECK(st.error().message.find("80:FD") != std::string::npos);
    CHECK((*t)->modules.size() == 2);
    CHECK((*t)->modules[1].arc == "system.arc");
}

TEST_CASE("vm store 0A pops the address first, 09 the value first") {
    Fixture f;
    // 0A: [value][address] store ; 09: [address][value] store, keeping the value
    f.provider.put("main", Asm().i32(0x1234).i32(0x100).raw({0x0a, 0x02}).i32(0x104).i32(0x5678).raw({0x09, 0x02}).i32(0x108).raw({0x0a, 0x02}).ret());
    REQUIRE(f.vm.spawn(small(), "x.arc", "main"));
    REQUIRE(f.vm.run_frame(0).has_value());
    CHECK(g32(f.vm, 0x100) == 0x1234);
    CHECK(g32(f.vm, 0x104) == 0x5678);
    CHECK(g32(f.vm, 0x108) == 0x5678); // the value 09 left on the stack went to 0x108 through 0A
}

TEST_CASE("80:45 ends only the current thread") {
    Fixture f;
    f.provider.put("ending", Asm().sub(0x80, 0x45).set32(0x100, 99).ret());
    f.provider.put("other", Asm().set32(0x104, 42).ret());
    REQUIRE(f.vm.spawn(small(), "x.arc", "ending"));
    REQUIRE(f.vm.spawn(small(), "x.arc", "other"));
    auto result = f.vm.run_frame(0);
    REQUIRE(result);
    CHECK(*result == FrameStatus::AllThreadsDead);
    CHECK(g32(f.vm, 0x100) == 0);
    CHECK(g32(f.vm, 0x104) == 42);
}
