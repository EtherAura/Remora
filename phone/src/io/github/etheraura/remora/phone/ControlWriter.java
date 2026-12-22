package io.github.etheraura.remora.phone;

import java.util.concurrent.ExecutorService;
import java.util.function.Consumer;

/** Keep the newest unsent position between button, finger and other control events. */
final class ControlWriter {
    private final ExecutorService worker;
    private final Consumer<byte[]> write;
    private Move pending;

    ControlWriter(ExecutorService singleThread, Consumer<byte[]> write) {
        this.worker = singleThread;
        this.write = write;
    }

    synchronized void send(byte[] message, boolean move) {
        if (worker.isShutdown()) return;
        if (!move) {
            pending = null; // the preceding move keeps its place, even if another follows
            worker.execute(() -> write.accept(message));
        } else if (pending != null) {
            pending.positions = message;
        } else {
            pending = new Move(message);
            worker.execute(pending);
        }
    }

    private final class Move implements Runnable {
        byte[] positions;

        Move(byte[] positions) {
            this.positions = positions;
        }

        @Override
        public void run() {
            byte[] sample;
            synchronized (ControlWriter.this) {
                if (pending == this) pending = null;
                sample = positions;
            }
            write.accept(sample); // a stalled socket must never block touch dispatch
        }
    }

    synchronized void close() {
        pending = null;
        worker.shutdownNow();
    }
}
