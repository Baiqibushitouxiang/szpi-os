package org.szpi.companion;

import java.util.ArrayDeque;

// 所有方法及定时回调在同一线程运行。已提交的 ATT 写只能等待回调或关闭连接。
final class WriteQueue {
    interface Timer {
        void after(Runnable task, long millis);
        void remove(Runnable task);
    }
    interface Start { boolean run(); }
    enum Kind { CCCD, VALUE }
    private static final class Op {
        final Kind kind;
        final Object owner;
        final Start start;
        final Runnable issued;
        Op(Kind kind, Object owner, Start start, Runnable issued) {
            this.kind = kind;
            this.owner = owner;
            this.start = start;
            this.issued = issued;
        }
    }
    private final ArrayDeque<Op> pending = new ArrayDeque<>();
    private final Timer timer;
    private final Runnable failure;
    private final Runnable timeout = this::fail;
    private Op current;
    private boolean closed;

    WriteQueue(Timer timer, Runnable failure) { this.timer = timer; this.failure = failure; }

    void add(Kind kind, Object owner, Start write, Runnable issued) {
        if (closed) return;
        if (pending.size() >= 128) { fail(); return; }
        pending.add(new Op(kind, owner, write, issued));
        pump();
    }

    void completed(Kind kind, boolean ok) {
        if (closed) return;
        if (!ok || current == null || current.kind != kind) { fail(); return; }
        timer.remove(timeout);
        current = null;
        pump();
    }

    private void pump() {
        if (closed || current != null || pending.isEmpty()) return;
        current = pending.remove();
        try {
            if (!current.start.run()) { fail(); return; }
        } catch (RuntimeException e) { fail(); return; }
        timer.after(timeout, 5000);
        if (current.issued != null) current.issued.run();
    }

    void discard(Object owner) { pending.removeIf(op -> op.owner == owner); }
    void close() {
        closed = true;
        timer.remove(timeout);
        current = null;
        pending.clear();
    }
    private void fail() {
        if (closed) return;
        close();
        failure.run();
    }
}
