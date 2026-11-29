// 32-bit guest handles: kind in the low 2 bits, a 6-bit reuse serial above that, and the table
// index in the top 24 bits; 0 is null.
#include <cstdio>

#include "check.h"
#include "zb/jni_handles.h"

int main() {
    using zb::HandleKind;
    using Ref = std::optional<std::uint64_t>;

    CHECK(!zb::handle_kind(0));
    CHECK(zb::handle_kind(zb::make_handle(HandleKind::Global, 7)) == HandleKind::Global);
    CHECK(zb::handle_index(zb::make_handle(HandleKind::WeakGlobal, 7)) == 7);

    // make_handle / handle_serial round trip, including the mod-64 wrap.
    CHECK(zb::handle_serial(zb::make_handle(HandleKind::Local, 5, 0)) == 0);
    CHECK(zb::handle_serial(zb::make_handle(HandleKind::Local, 5, 63)) == 63);
    CHECK(zb::handle_serial(zb::make_handle(HandleKind::Local, 5, 64)) == 0);   // wraps mod 64
    CHECK(zb::handle_serial(zb::make_handle(HandleKind::Local, 5, 65)) == 1);
    CHECK(zb::handle_index(zb::make_handle(HandleKind::Local, 5, 65)) == 5);

    zb::LocalHandles locals;
    CHECK(locals.add(0) == 0);
    CHECK(locals.get(0) == Ref(0));
    const std::uint32_t a = locals.add(0x7F00000000A0ull);  // base frame created on demand
    CHECK(locals.frame_count() == 1);
    CHECK(a != 0 && zb::handle_kind(a) == HandleKind::Local);
    CHECK(locals.get(a) == Ref(0x7F00000000A0ull));

    locals.push_frame();
    const std::uint32_t b = locals.add(0x7F00000000B0ull);
    const std::uint32_t c = locals.add(0x7F00000000C0ull);
    CHECK(locals.remove(b) == Ref(0x7F00000000B0ull));
    CHECK(!locals.get(b));     // deleted
    CHECK(!locals.remove(b));  // double delete is invalid
    const std::vector<std::uint64_t> released = locals.pop_frame();
    CHECK(released.size() == 1 && released[0] == 0x7F00000000C0ull);
    CHECK(!locals.get(c));                           // gone with its frame
    CHECK(locals.get(a) == Ref(0x7F00000000A0ull));  // outer frame intact
    CHECK(!locals.get(zb::make_handle(HandleKind::Global, 0)));  // wrong kind
    CHECK(!locals.get(zb::make_handle(HandleKind::Local, 99)));  // out of range
    CHECK(locals.remove(0) == Ref(0));                           // DeleteLocalRef(NULL) is allowed
    CHECK(locals.pop_frame().size() == 1);
    CHECK(locals.pop_frame().empty() && locals.frame_count() == 0);

    // Stale local after pop: a slot reused by a new frame must not answer to the old handle.
    {
        zb::LocalHandles stale;
        stale.push_frame();
        const std::uint32_t h1 = stale.add(0x1111);
        CHECK(stale.pop_frame().size() == 1);  // releases the frame, bumps the slot's serial
        const std::uint32_t h2 = stale.add(0x2222);  // lands on the same slot index
        CHECK(zb::handle_index(h1) == zb::handle_index(h2));
        CHECK(h1 != h2);
        CHECK(!stale.get(h1));               // stale handle, wrong serial
        CHECK(stale.get(h2) == Ref(0x2222));  // new handle is valid
    }

    // LIFO reclaim: repeatedly adding and immediately removing the top-of-frame slot must not
    // grow the underlying storage without bound.
    {
        zb::LocalHandles lifo;
        lifo.push_frame();
        for (int i = 0; i < 1000000; ++i) {
            const std::uint32_t h = lifo.add(0x3000 + static_cast<std::uint64_t>(i));
            CHECK(lifo.remove(h) == Ref(0x3000 + static_cast<std::uint64_t>(i)));
        }
        const std::uint32_t y = lifo.add(0x4000);
        CHECK(zb::handle_index(y) < 2);
    }

    // Remove from an outer frame: releasing a's slot must not disturb b in the inner frame, and
    // popping the inner frame must release only b.
    {
        zb::LocalHandles outer;
        outer.push_frame();
        const std::uint32_t oa = outer.add(0x5A);
        outer.push_frame();
        const std::uint32_t ob = outer.add(0x5B);
        bool in_top = true;
        CHECK(outer.remove_with_scope(oa, in_top) == Ref(0x5A));
        CHECK(!in_top);
        CHECK(outer.get(ob) == Ref(0x5B));  // still valid, unaffected by the outer removal
        const std::vector<std::uint64_t> rel = outer.pop_frame();
        CHECK(rel.size() == 1 && rel[0] == 0x5B);
    }

    // Outer-frame remove + inner pop_frame + re-add loop: must reuse outer-frame slots without
    // unbounded growth, both when trailing slots trim and when a live slot remains after the hole.
    {
        zb::LocalHandles loop_trim;
        loop_trim.push_frame();
        for (int i = 0; i < 2000; ++i) {
            const std::uint32_t h = loop_trim.add(0x7000 + static_cast<std::uint64_t>(i));
            loop_trim.push_frame();
            (void)loop_trim.add(0x8000 + static_cast<std::uint64_t>(i));
            bool in_top = true;
            CHECK(loop_trim.remove_with_scope(h, in_top) == Ref(0x7000 + static_cast<std::uint64_t>(i)));
            CHECK(!in_top);
            CHECK(loop_trim.pop_frame().size() == 1);
        }
        const std::uint32_t after_trim = loop_trim.add(0x7FFF);
        CHECK(zb::handle_index(after_trim) < 2);

        zb::LocalHandles loop_hole;
        loop_hole.push_frame();
        const std::uint32_t first = loop_hole.add(0xA000);
        const std::uint32_t anchor = loop_hole.add(0xA001);
        std::uint32_t cur = first;
        for (int i = 0; i < 2000; ++i) {
            loop_hole.push_frame();
            (void)loop_hole.add(0xB000 + static_cast<std::uint64_t>(i));
            bool in_top = true;
            CHECK(loop_hole.remove_with_scope(cur, in_top) == Ref(0xA000 + static_cast<std::uint64_t>(i == 0 ? 0 : 0x100 + i)));
            CHECK(!in_top);
            CHECK(loop_hole.pop_frame().size() == 1);
            cur = loop_hole.add(0xA100 + static_cast<std::uint64_t>(i + 1));
            CHECK(zb::handle_index(cur) == zb::handle_index(first));
        }
        CHECK(loop_hole.get(anchor) == Ref(0xA001));
    }

    // 64-cycle serial wraparound on LocalHandles: serial advances mod 64 across slot reuse.
    {
        zb::LocalHandles wrap;
        wrap.push_frame();
        const std::uint32_t initial = wrap.add(0xC000);
        CHECK(zb::handle_serial(initial) == 0);
        CHECK(wrap.remove(initial) == Ref(0xC000));
        for (std::uint32_t cycle = 1; cycle < 64; ++cycle) {
            const std::uint32_t h = wrap.add(0xC000 + cycle);
            CHECK(zb::handle_index(h) == zb::handle_index(initial));
            CHECK(zb::handle_serial(h) == cycle);
            CHECK(h != initial);
            CHECK(wrap.remove(h) == Ref(0xC000 + cycle));
        }
        const std::uint32_t wrapped = wrap.add(0xC040);
        CHECK(zb::handle_index(wrapped) == zb::handle_index(initial));
        CHECK(zb::handle_serial(wrapped) == 0);
        CHECK(wrapped == initial);
    }

    // ArgLocal handles: process-global monotonic 30-bit handles, unique across LocalHandles
    // instances (simulating concurrent threads), supporting get/remove/remove_with_scope/pop_frame.
    {
        zb::LocalHandles t1;
        zb::LocalHandles t2;
        CHECK(t1.add_arg(0) == 0);
        t1.push_frame();
        t2.push_frame();
        const std::uint32_t arg1 = t1.add_arg(0xD001);
        const std::uint32_t arg2 = t2.add_arg(0xD002);
        CHECK(arg1 != 0 && arg2 != 0 && arg1 != arg2);
        CHECK(zb::handle_kind(arg1) == HandleKind::ArgLocal);
        CHECK(zb::handle_kind(arg2) == HandleKind::ArgLocal);
        CHECK(t1.get(arg1) == Ref(0xD001) && !t1.get(arg2));
        CHECK(t2.get(arg2) == Ref(0xD002) && !t2.get(arg1));

        // Deleting an ArgLocal from an inner frame reports in_top_frame == false.
        t1.push_frame();
        const std::uint32_t inner_arg = t1.add_arg(0xD003);
        bool in_top = false;
        CHECK(t1.remove_with_scope(inner_arg, in_top) == Ref(0xD003));
        CHECK(in_top);
        CHECK(t1.remove_with_scope(arg1, in_top) == Ref(0xD001));
        CHECK(!in_top);
        CHECK(!t1.get(arg1) && !t1.remove(arg1));
        CHECK(t1.pop_frame_with_handles().empty());
        CHECK(t1.pop_frame_with_handles().empty());

        // Popping returns active ArgLocal handles with their exact guest handle values.
        const std::vector<zb::LocalRelease> t2_rel = t2.pop_frame_with_handles();
        CHECK(t2_rel.size() == 1 && t2_rel[0].handle == arg2 && t2_rel[0].ref == 0xD002);
        CHECK(!t2.get(arg2));
    }

    // pop_frame_with_handles: the same release, plus the handle the guest was given, so a caller
    // can retire it. The plain pop_frame keeps answering bare references.
    {
        zb::LocalHandles handles;
        handles.push_frame();
        const std::uint32_t ha = handles.add(0x9001);
        const std::uint32_t hb = handles.add(0x9002);
        const std::vector<zb::LocalRelease> released = handles.pop_frame_with_handles();
        CHECK(released.size() == 2);
        CHECK(released[0].handle == ha && released[0].ref == 0x9001);
        CHECK(released[1].handle == hb && released[1].ref == 0x9002);
        CHECK(handles.pop_frame_with_handles().empty());
    }

    // RetiredLocals: a guest may use a local reference after the native call that received it,
    // which release ART tolerates. Entries are bounded, least recently used first.
    {
        zb::RetiredLocals retired;
        std::vector<std::shared_ptr<zb::RetiredLocals::Entry>> pinned;
        CHECK(!retired.get(0));
        CHECK(!retired.pin(0, pinned) && pinned.empty());
        CHECK(!retired.remove(0));
        CHECK(!retired.get(zb::make_handle(HandleKind::Local, 0)));
        CHECK(!retired.add(0, 0x10));
        CHECK(retired.add(0x11, 0x20) == std::nullopt);
        CHECK(retired.get(0x11) == Ref(0x20));
        CHECK(retired.size() == 1);
        // A repeated handle replaces the entry and hands the replaced reference back to be deleted.
        CHECK(retired.add(0x11, 0x21) == Ref(0x20));
        CHECK(retired.get(0x11) == Ref(0x21));
        CHECK(retired.size() == 1);
        // DeleteLocalRef on a retired handle forgets the entry.
        CHECK(retired.remove(0x11) == Ref(0x21));
        CHECK(!retired.get(0x11) && !retired.remove(0x11));

        // A lookup marks the entry recently used, so the untouched one is evicted first.
        CHECK(retired.add(0x12, 0x30) == std::nullopt);
        CHECK(retired.add(0x13, 0x31) == std::nullopt);
        CHECK(retired.get(0x12) == Ref(0x30));
        for (std::size_t i = 0; i < zb::RetiredLocals::kMaxEntries - 2; ++i) {
            const std::uint32_t handle = zb::make_handle(HandleKind::Local, static_cast<std::uint32_t>(1000 + i));
            retired.add(handle, 0x1000 + i);
        }
        CHECK(retired.size() == zb::RetiredLocals::kMaxEntries);
        const std::uint32_t extra = zb::make_handle(HandleKind::Local, 5000);
        CHECK(retired.add(extra, 0x5000) == Ref(0x31));  // 0x13 was the least recently used
        CHECK(retired.get(0x12) == Ref(0x30));
        CHECK(retired.get(extra) == Ref(0x5000));
    }

    // RetiredLocals::add LRU recency refresh on replacement: replacing the oldest handle moves it
    // to most recently used so the second-oldest handle is evicted instead.
    {
        zb::RetiredLocals lru;
        const std::uint32_t h0 = 0x100;  // ArgLocal
        const std::uint32_t h1 = 0x104;
        CHECK(lru.add(h0, 0xA0) == std::nullopt);
        CHECK(lru.add(h1, 0xA1) == std::nullopt);
        for (std::size_t i = 2; i < zb::RetiredLocals::kMaxEntries; ++i) {
            CHECK(lru.add(static_cast<std::uint32_t>(0x200 + 4 * i), 0x2000 + i) == std::nullopt);
        }
        // Replace h0 (currently oldest): must refresh h0 to MRU.
        CHECK(lru.add(h0, 0xA00) == Ref(0xA0));
        // Inserting one more entry must evict h1 (now oldest), NOT h0.
        CHECK(lru.add(0x9000, 0x9000) == Ref(0xA1));
        CHECK(lru.get(h0) == Ref(0xA00));
        CHECK(!lru.get(h1));
    }

    // RetiredLocals::pin / unpin deferred deletion across eviction, replacement, and remove.
    {
        zb::RetiredLocals pinned_table;
        std::vector<std::shared_ptr<zb::RetiredLocals::Entry>> pins;
        const std::uint32_t h_evict = 0x400;
        const std::uint32_t h_replace = 0x404;
        const std::uint32_t h_remove = 0x408;

        // 1. Eviction while pinned: add() defers deletion until unpin().
        CHECK(pinned_table.add(h_evict, 0xE001) == std::nullopt);
        CHECK(pinned_table.pin(h_evict, pins) == Ref(0xE001));
        CHECK(pins.size() == 1);
        for (std::size_t i = 0; i < zb::RetiredLocals::kMaxEntries; ++i) {
            const auto evicted = pinned_table.add(static_cast<std::uint32_t>(0x1000 + 4 * i), 0x3000 + i);
            CHECK(!evicted);  // h_evict was pinned, so eviction must not return it yet
        }
        CHECK(!pinned_table.get(h_evict));
        CHECK(pinned_table.unpin(pins.back()) == Ref(0xE001));
        pins.clear();

        // 2. Replacement while doubly pinned: only the final unpin returns the replaced ref.
        CHECK(pinned_table.add(h_replace, 0xE002) != std::nullopt);  // evicts an unpinned filler
        CHECK(pinned_table.pin(h_replace, pins) == Ref(0xE002));
        CHECK(pinned_table.pin(h_replace, pins) == Ref(0xE002));
        CHECK(pins.size() == 2);
        CHECK(pinned_table.add(h_replace, 0xE222) == std::nullopt);  // deferred while pinned
        CHECK(pinned_table.get(h_replace) == Ref(0xE222));
        CHECK(pinned_table.unpin(pins[0]) == std::nullopt);  // still pinned once
        CHECK(pinned_table.unpin(pins[1]) == Ref(0xE002));   // last pin releases old ref
        pins.clear();

        // 3. DeleteLocalRef (remove) while pinned: reports found=true, defers deletion to unpin.
        CHECK(pinned_table.add(h_remove, 0xE003) != std::nullopt);
        CHECK(pinned_table.pin(h_remove, pins) == Ref(0xE003));
        std::optional<std::uint64_t> to_delete;
        CHECK(pinned_table.remove(h_remove, to_delete));
        CHECK(!to_delete);
        CHECK(!pinned_table.get(h_remove));
        CHECK(!pinned_table.remove(h_remove, to_delete));
        CHECK(pinned_table.unpin(pins.back()) == Ref(0xE003));
        pins.clear();
    }

    zb::GlobalHandles globals(HandleKind::Global);
    const std::uint32_t g1 = globals.add(0x10);
    const std::uint32_t g2 = globals.add(0x20);
    CHECK(zb::handle_kind(g1) == HandleKind::Global && g1 != g2);
    CHECK(globals.get(g2) == Ref(0x20));
    CHECK(globals.remove(g1) == Ref(0x10));
    CHECK(!globals.get(g1) && !globals.remove(g1));
    const std::uint32_t g3 = globals.add(0x30);
    CHECK(zb::handle_index(g3) == zb::handle_index(g1) && g3 != g1);  // freed slot reused, new serial
    CHECK(!globals.get(zb::make_handle(HandleKind::WeakGlobal, zb::handle_index(g2))));  // kind mismatch
    CHECK(!globals.get(zb::make_handle(HandleKind::Local, zb::handle_index(g2))));       // kind mismatch
    CHECK(!globals.get(0x40));                                                           // ArgLocal mismatch
    CHECK(!globals.remove(0x40));

    // GlobalHandles FIFO reuse & 64-cycle serial wraparound: freed slots rotate FIFO to avoid
    // immediate ABA reuse.
    {
        zb::GlobalHandles fifo(HandleKind::Global);
        const std::uint32_t a1 = fifo.add(0x101);
        const std::uint32_t a2 = fifo.add(0x102);
        const std::uint32_t a3 = fifo.add(0x103);
        CHECK(fifo.remove(a1) == Ref(0x101));
        CHECK(fifo.remove(a2) == Ref(0x102));
        CHECK(fifo.remove(a3) == Ref(0x103));
        const std::uint32_t b1 = fifo.add(0x201);
        const std::uint32_t b2 = fifo.add(0x202);
        const std::uint32_t b3 = fifo.add(0x203);
        CHECK(zb::handle_index(b1) == zb::handle_index(a1));
        CHECK(zb::handle_index(b2) == zb::handle_index(a2));
        CHECK(zb::handle_index(b3) == zb::handle_index(a3));
        CHECK(zb::handle_serial(b1) == 1 && zb::handle_serial(b2) == 1 && zb::handle_serial(b3) == 1);
    }

    // Global use-after-delete: a stale handle to a reused slot must be rejected by both get and
    // remove.
    {
        zb::GlobalHandles gg(HandleKind::Global);
        const std::uint32_t g = gg.add(0x60);
        CHECK(gg.remove(g) == Ref(0x60));
        const std::uint32_t reused = gg.add(0x70);  // reuses g's slot
        CHECK(zb::handle_index(reused) == zb::handle_index(g));
        CHECK(!gg.get(g));
        CHECK(!gg.remove(g));
        CHECK(gg.get(reused) == Ref(0x70));
    }

    zb::IdTable ids;
    CHECK(ids.intern(0) == 0);
    const std::uint32_t m1 = ids.intern(0x7F0000001000ull);
    const std::uint32_t m2 = ids.intern(0x7F0000002000ull);
    CHECK(m1 == 1 && m2 == 2 && ids.intern(0x7F0000001000ull) == m1);
    CHECK(ids.get(m2) == Ref(0x7F0000002000ull));
    CHECK(!ids.get(3));

    std::printf("jni_handles_test ok\n");
    return 0;
}
