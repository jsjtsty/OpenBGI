#include <algorithm>
#include <cstdio>
#include <utility>

#include "vm/vm.hpp"

namespace obgi::vm {

std::string subop_name(std::uint16_t id) {
    char buf[8];
    std::snprintf(buf, sizeof buf, "%02X:%02X", id >> 8, id & 0xff);
    return buf;
}

Word Thread::available_program_limit() const {
    Word limit = program_limit ? program_limit : config.program_capacity;
    for (const auto& r : program_children) limit = std::min(limit, r.start);
    return limit;
}

Word Thread::available_stack_limit() const {
    Word limit = stack_limit ? stack_limit : static_cast<Word>(stack().size());
    for (const auto& r : stack_children) limit = std::min(limit, r.start);
    return limit;
}

Result<Word> Vm::load_module(Thread& t, std::string_view arc, std::string_view name) {
    auto block = provider.load(arc, name);
    if (!block) return std::unexpected(block.error());
    // A _bp block starts with {code offset, code length}; only the code is copied into the program area.
    if (block->size() < 8) return fail(Errc::Format, "program block too short: " + std::string(name));
    Word off = load_u32le(block->data()), n = load_u32le(block->data() + 4);
    if (static_cast<std::uint64_t>(off) + n > block->size())
        return fail(Errc::Format, "truncated program block: " + std::string(name));
    Word start = t.modules.empty() ? t.program_base : t.modules.back().start + t.modules.back().size;
    if (static_cast<std::uint64_t>(start) + n > t.available_program_limit())
        return fail(Errc::Range, "thread program capacity exceeded loading " + std::string(name));
    if (t.program().size() < static_cast<std::size_t>(start) + n) t.program().resize(static_cast<std::size_t>(start) + n);
    std::copy_n(block->begin() + off, n, t.program().begin() + start);
    t.modules.push_back({start, n, std::string(arc), std::string(name)});
    return start;
}

Result<void> Vm::unload_module(Thread& t) {
    if (t.modules.empty()) return fail(Errc::Range, "no program block to unload");
    t.modules.pop_back();
    return {};
}

Result<Thread*> Vm::spawn(const ThreadConfig& cfg, std::string_view arc, std::string_view name) {
    auto t = std::make_unique<Thread>();
    t->id = next_id_;
    t->config = cfg;
    t->program_limit = cfg.program_capacity;
    t->stack_limit = cfg.stack_size;
    t->stack().assign(cfg.stack_size, 0);
    t->expr.assign(std::max<Word>(cfg.expr_slots, 1), 0);
    auto start = load_module(*t, arc, name);
    if (!start) return std::unexpected(start.error());
    t->ip = *start;
    ++next_id_;
    threads_.push_back(std::move(t));
    return threads_.back().get();
}

Result<Thread*> Vm::spawn_child(Thread& parent, Word expr_slots, Word program_size, Word stack_size, Word entry) {
    if (!expr_slots || entry >= parent.program().size()) return fail(Errc::Range, "invalid child thread entry or expression stack size");
    auto reserve = [](Word base, Word limit, Word size, const std::vector<MemoryReservation>& used) -> std::optional<Word> {
        auto sorted = used;
        std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.start > b.start; });
        Word end = limit;
        for (const auto& r : sorted) {
            if (end >= size && end - size >= r.start + r.size) return end - size;
            end = r.start;
        }
        if (end >= size && end - size >= base) return end - size;
        return std::nullopt;
    };
    const Word occupied = parent.modules.empty() ? parent.program_base : parent.modules.back().start + parent.modules.back().size;
    auto code = reserve(occupied, parent.program_limit, program_size, parent.program_children);
    auto data = reserve(parent.stack_base, parent.stack_limit, stack_size, parent.stack_children);
    if (!code || !data || *data < parent.sp) return fail(Errc::Range, "insufficient parent memory for child thread");
    auto child = std::make_unique<Thread>();
    child->id = next_id_++;
    child->parent_id = parent.id;
    child->address_space = parent.address_space;
    child->program_base = *code; child->program_limit = *code + program_size;
    child->stack_base = *data; child->stack_limit = *data + stack_size;
    child->config = {expr_slots, child->program_limit, stack_size};
    child->expr.assign(expr_slots, 0);
    child->sp = *data; child->ip = entry;
    if (parent.program().size() < child->program_limit) parent.program().resize(child->program_limit);
    parent.program_children.push_back({child->id, *code, program_size});
    parent.stack_children.push_back({child->id, *data, stack_size});
    threads_.push_back(std::move(child));
    return threads_.back().get();
}

Thread* Vm::find(Word id) {
    for (auto& t : threads_)
        if (t->id == id && !t->dead) return t.get();
    return nullptr;
}

Result<int> Vm::run_slice(Thread& t) {
    for (std::size_t n = 0; n < kSliceLimit; ++n) {
        auto rc = step(t);
        if (!rc) return rc;
        if (*rc != Continue) return rc;
    }
    return static_cast<int>(Continue); // slice budget used up; the thread keeps its place for next frame
}

Vm::~Vm() {
    for (auto& t : threads_) cancel_wait(*t);
}

void Vm::cancel_wait(Thread& t) {
    if (t.wait.cleanup) t.wait.cleanup();
    if (t.wait.kind == WaitObject::Kind::InputTime && t.wait.interrupt_input && wait_input)
        wait_input->end(t.wait.input_priority);
    t.wait = {};
}

void Vm::collect_dead() {
    for (auto& t : threads_)
        if (t->dead) {
            cancel_wait(*t);
            if (exclusive_thread == t->id) exclusive_thread = 0;
        }
    std::vector<Word> removable;
    for (const auto& t : threads_)
        if (t->dead && t->program_children.empty() && t->stack_children.empty()) removable.push_back(t->id);
    for (auto& t : threads_) if (t->parent_id && std::find(removable.begin(), removable.end(), t->id) != removable.end()) {
        for (auto& p : threads_) if (p->id == t->parent_id) {
            std::erase_if(p->program_children, [&](const auto& r) { return r.owner == t->id; });
            std::erase_if(p->stack_children, [&](const auto& r) { return r.owner == t->id; });
        }
    }
    std::erase_if(threads_, [&](const auto& t) { return std::find(removable.begin(), removable.end(), t->id) != removable.end(); });
}

Result<WaitUpdate> Vm::update_wait(Thread& t) {
    auto& w = t.wait;
    switch (w.kind) {
    case WaitObject::Kind::None: return WaitUpdate::complete();
    case WaitObject::Kind::Time:
        if (w.notified && w.interrupt) {
            w.interrupt(w.notification);
            if (w.values.size() == 2) w.values[1] = w.notification == 0 ? 0xffffffffu : 1;
            return WaitUpdate::complete(w.values);
        }
        return now_ms >= w.until ? WaitUpdate::complete(w.values) : WaitUpdate::pending();
    case WaitObject::Kind::Frame:
        return static_cast<std::int64_t>(frame) >= w.until ? WaitUpdate::complete(w.values) : WaitUpdate::pending();
    case WaitObject::Kind::InputTime:
        if (now_ms >= w.until || w.notified) return WaitUpdate::complete({0});
        if (w.interrupt_input && wait_input && wait_input->triggered(w.input_priority)) return WaitUpdate::complete({1});
        return WaitUpdate::pending();
    case WaitObject::Kind::Resource:
        if (!resource_signal_active_) return WaitUpdate::pending();
        if (w.notified) return WaitUpdate::complete(std::vector<Word>(w.result_count, 0));
        if (!w.poll) return fail(Errc::Format, "resource wait has no completion handler");
        return w.poll({now_ms, frame, w.notified});
    case WaitObject::Kind::Poll:
        if (!w.poll) return fail(Errc::Format, "wait has no update function");
        return w.poll({now_ms, frame, w.notified});
    }
    return fail(Errc::Format, "unknown wait kind");
}

Result<void> Vm::deliver_wait(Thread& t, const WaitUpdate& result) {
    if (result.values.size() != t.wait.result_count || t.depth != t.wait.resume_depth)
        return fail(Errc::Format, "completion stack mismatch for " + subop_name(t.wait.opcode));
    const auto opcode = t.wait.opcode;
    Ctx context(*this, t);
    for (Word value : result.values) context.push(value);
    if (trace_completion) trace_completion(t, opcode, result.values);
    cancel_wait(t);
    return {};
}

Result<FrameStatus> Vm::dispatch(bool resources_only) {
    bool skip_rest = false;
    bool retain_resource_signal = false;
    const bool event_dispatch = resources_only;
    std::size_t slices = 0;
    std::size_t i = 0;
    while (i < threads_.size()) {
        Thread& t = *threads_[i];
        if (t.dead) { ++i; continue; }
        if (exclusive_thread && t.id != exclusive_thread) {
            if (resource_signal_active_ && t.wait.kind == WaitObject::Kind::Resource) retain_resource_signal = true;
            ++i; continue;
        }
        if (resources_only && t.wait.kind != WaitObject::Kind::Resource) { ++i; continue; }
        // A message must wake the thread promptly even if its ordinary update is paced.
        if (t.yield_due_us && t.queue.empty() && t.id != exclusive_thread) {
            const auto interval = yield_interval ? yield_interval(t) : 0;
            if (interval != t.yield_interval_us) {
                if (!interval) t.yield_due_us = 0;
                else t.yield_due_us += std::int64_t(interval) - t.yield_interval_us;
                t.yield_interval_us = interval;
            }
            if (t.yield_due_us && now_ms * 1000 < t.yield_due_us) { ++i; continue; }
        }
        if (!t.queue.empty()) t.yield_due_us = 0;
        if (t.wait.kind != WaitObject::Kind::None) {
            auto update = update_wait(t);
            if (!update) {
                update.error().message = "thread " + std::to_string(t.id) + ": " + subop_name(t.wait.opcode) + ": " + update.error().message;
                return std::unexpected(update.error());
            }
            if (update->status == WaitUpdate::Status::Pending) { ++i; continue; }
            if (update->status == WaitUpdate::Status::SuppressFrame) skip_rest = true;
            if (auto delivered = deliver_wait(t, *update); !delivered) return std::unexpected(delivered.error());
        }
        if (skip_rest) { ++i; continue; }
        if (event_dispatch && slices++ >= 256) {
            // Preserve responsiveness; the next frame will continue remaining work.
            retain_resource_signal = true;
            break;
        }
        auto rc = run_slice(t);
        if (!rc) {
            rc.error().message = "thread " + std::to_string(t.id) + ": " + rc.error().message;
            return std::unexpected(rc.error());
        }
        switch (*rc) {
        case NextThread: {
            const std::uint32_t interval = yield_interval ? yield_interval(t) : 0;
            if (interval && t.id != exclusive_thread) {
                const auto now_us = now_ms * 1000;
                if (!t.yield_due_us || t.yield_interval_us != interval || t.yield_due_us < now_us - interval)
                    t.yield_due_us = now_us;
                t.yield_interval_us = interval;
                t.yield_due_us += interval;
            } else {
                t.yield_due_us = 0;
                t.yield_interval_us = 0;
            }
            ++i;
            break;
        }
        case ExitThread:
            t.dead = true;
            if (exclusive_thread == t.id) exclusive_thread = 0;
            ++i;
            break;
        case StayThread:
            // Recheck a newly installed wait in this pass, just as in a frame.
            break;
        case SwitchThread: {
            if (switch_target == 0) { skip_rest = true; ++i; break; }
            auto it = std::find_if(threads_.begin(), threads_.end(),
                                   [&](auto& p) { return p->id == switch_target && !p->dead; });
            if (it == threads_.end()) { i = threads_.size(); break; }
            // The explicit switch takes precedence over the event-only filter.
            // Retain the event for waiters earlier than the target.
            if (resources_only && resource_signal_active_) retain_resource_signal = true;
            resources_only = false;
            (*it)->yield_due_us = 0; // an explicit thread switch takes precedence over pacing
            i = static_cast<std::size_t>(it - threads_.begin());
            break;
        }
        case SkipFrame:
            skip_rest = true;
            ++i;
            break;
        default: ++i; break;
        }
    }
    resource_signal_pending_ = resource_signal_pending_ || retain_resource_signal || (resource_signal_active_ && skip_rest);
    if (skip_rest) resource_pass_suppressed_ = true;
    const bool all_dead = std::none_of(threads_.begin(), threads_.end(), [](const auto& thread) { return !thread->dead; });
    return all_dead ? FrameStatus::AllThreadsDead : FrameStatus::Ok;
}

Result<FrameStatus> Vm::run_frame(std::int64_t now) {
    now_ms = now;
    resource_pass_suppressed_ = false;
    resource_signal_active_ = std::exchange(resource_signal_pending_, false);
    if (frame_hook) frame_hook(now);
    auto result = dispatch(false);
    resource_signal_active_ = false;
    if (result) { ++frame; collect_dead(); }
    return result;
}

Result<FrameStatus> Vm::resources_ready(std::int64_t now) {
    now_ms = std::max(now_ms, now);
    if (resource_pass_suppressed_) { resource_signal_pending_ = true; return FrameStatus::Ok; }
    resource_signal_pending_ = false;
    resource_signal_active_ = true;
    auto result = dispatch(true);
    resource_signal_active_ = false;
    if (result) collect_dead();
    return result;
}

} // namespace obgi::vm
