package org.szpi.companion;

import static org.junit.Assert.*;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import org.junit.Test;

public final class WriteQueueTest implements WriteQueue.Timer {
    private final List<Integer> issued = new ArrayList<>();
    private Runnable clock;
    private int failures;
    private final WriteQueue q = new WriteQueue(this, () -> failures++);
    public void after(Runnable task, long ms) { assertNull(clock); assertTrue(ms > 0); clock = task; }
    public void remove(Runnable task) { if (clock == task) clock = null; }
    private void add(WriteQueue.Kind kind, Object owner, int n) {
        q.add(kind, owner, () -> true, () -> issued.add(n));
    }
    @Test public void descriptorAndFramesShareOneSlotAndCancelDropsOnlyPending() {
        Object token = new Object();
        add(WriteQueue.Kind.CCCD, this, 0);
        add(WriteQueue.Kind.VALUE, token, 1);
        add(WriteQueue.Kind.VALUE, token, 2);
        assertEquals(Arrays.asList(0), issued);
        q.completed(WriteQueue.Kind.CCCD, true);
        q.discard(token);
        add(WriteQueue.Kind.VALUE, this, 9);
        assertEquals(Arrays.asList(0, 1), issued);
        q.completed(WriteQueue.Kind.VALUE, true);
        assertEquals(Arrays.asList(0, 1, 9), issued);
        q.completed(WriteQueue.Kind.VALUE, true);
        assertNull(clock);
    }
    @Test public void timeoutPreventsLateCallbackFromAdvancingQueue() {
        add(WriteQueue.Kind.VALUE, this, 1);
        add(WriteQueue.Kind.VALUE, this, 2);
        clock.run();
        q.completed(WriteQueue.Kind.VALUE, true);
        add(WriteQueue.Kind.VALUE, this, 3);
        assertEquals(Arrays.asList(1), issued);
        assertEquals(1, failures);
        assertNull(clock);
    }
    @Test public void closingDiscardsWritesAndTimer() {
        add(WriteQueue.Kind.VALUE, this, 1);
        add(WriteQueue.Kind.VALUE, this, 2);
        q.close();
        q.completed(WriteQueue.Kind.VALUE, true);
        assertNull(clock);
        assertEquals(Arrays.asList(1), issued);
        assertEquals(0, failures);
    }
    @Test public void rejectedWriteImmediatelyClosesQueue() {
        q.add(WriteQueue.Kind.VALUE, this, () -> false, () -> fail());
        assertEquals(1, failures);
        assertNull(clock);
    }
}
