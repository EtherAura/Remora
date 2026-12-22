package io.github.etheraura.remora.phone;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executors;
import java.util.concurrent.ThreadPoolExecutor;
import java.util.concurrent.TimeUnit;

public final class ControlWriterTest {
    public static void main(String[] args) throws Exception {
        ThreadPoolExecutor worker = (ThreadPoolExecutor) Executors.newFixedThreadPool(1);
        List<Integer> sent = new ArrayList<>();
        CountDownLatch started = new CountDownLatch(1), resume = new CountDownLatch(1);
        ControlWriter writer = new ControlWriter(worker, bytes -> {
            started.countDown();
            try {
                if (!resume.await(5, TimeUnit.SECONDS)) throw new AssertionError("blocked UI");
            } catch (InterruptedException e) {
                throw new AssertionError(e);
            }
            for (byte b : bytes) sent.add((int) b);
        });
        try {
            writer.send(new byte[]{1}, false); // first finger down, socket stalls
            if (!started.await(5, TimeUnit.SECONDS)) throw new AssertionError("no write");
            for (int i = 0; i < 1000; ++i) writer.send(new byte[]{(byte) (i % 10)}, true);
            writer.send(new byte[]{2}, false); // second finger down
            writer.send(new byte[]{3, 4}, true);
            writer.send(new byte[]{5, 6}, true);
            writer.send(new byte[]{7}, false); // second finger up
            writer.send(new byte[]{8}, true);
            writer.send(new byte[]{9}, false); // first finger up
            if (worker.getQueue().size() != 6) throw new AssertionError("moves accumulated");
            resume.countDown();
            worker.submit(() -> {}).get(5, TimeUnit.SECONDS);
            writer.send(new byte[]{10}, true); // also deliver a lone move with no following event
            worker.submit(() -> {}).get(5, TimeUnit.SECONDS);
            if (!sent.equals(List.of(1, 9, 2, 5, 6, 7, 8, 9, 10))) throw new AssertionError(sent);
        } finally {
            resume.countDown();
            writer.close();
        }
        writer.send(new byte[]{11}, false);
        System.out.println("ControlWriterTest passed");
    }
}
