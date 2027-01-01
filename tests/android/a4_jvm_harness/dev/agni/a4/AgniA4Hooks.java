package dev.agni.a4;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

public final class AgniA4Hooks {
    public static native int registerHooks();

    public static native int testPendingException();
    public static native String refFrameEcho(String input);
    public static native long[] getRefCounters();
    public static native void resetRefCounters();
    public static native int testBadRegistrations();
    public static native int testSessionNegatives();
    public static native int testWorkerAttach(int threadCount);
    public static native void triggerFatalAbort();

    private static void check(boolean cond, String msg) {
        if (!cond) {
            throw new AssertionError("FAIL: " + msg);
        }
    }

    public static void main(String[] args) {
        System.loadLibrary("agni_a4_test");

        if (args.length > 0 && args[0].equals("--fatal-child")) {
            if (registerHooks() != 0) throw new AssertionError("registerHooks failed");
            triggerFatalAbort();
            return;
        }

        check(registerHooks() == 0, "registerHooks");
        AgniA4Native n = AgniA4Native.INSTANCE;

        // --- A4-03: Scalars, bool normalization, checked overflow ---
        check(n.nativeTotal(12L, 350L) == 4200L, "nativeTotal basic");
        check(n.nativeTotal(Long.MAX_VALUE, 2L) == -1L, "nativeTotal overflow sentinel");
        check(AgniA4Native.nativeTotalChecked(7L, 199L) == 1393L, "nativeTotalChecked static");
        check(n.nativeInvert(true) == false, "invert true");
        check(n.nativeInvert(false) == true, "invert false");

        boolean caughtOverflow = false;
        try {
            AgniA4Native.nativeTotalChecked(Long.MAX_VALUE, 2L);
        } catch (ArithmeticException ex) {
            caughtOverflow = true;
        }
        check(caughtOverflow, "nativeTotalChecked threw ArithmeticException on overflow");

        boolean caughtNeg = false;
        try {
            AgniA4Native.nativeTotalChecked(-1L, 100L);
        } catch (IllegalArgumentException ex) {
            caughtNeg = true;
        }
        check(caughtNeg, "nativeTotalChecked threw IllegalArgumentException on negative");

        // --- A4-03: Full Unicode / embedded-NUL / supplementary / unpaired surrogate corpus ---
        String[] strictCorpus = {
            "",
            "hello",
            "A\u0000B\u0000\u0000C",
            "caf\u00e9 \u062c\u0645\u064a\u0644 \u05e9\u05dc\u05d5\u05dd",
            "\u4e2d\u6587 \u0915\u0916\u0917 \uD7FF\uE000\uFFFF",
            "\uD83D\uDE00\uD83D\uDE80\uD83D\uDC68\u200D\uD83D\uDCBB",
            new String(new char[]{0xD800, 0xDC00, 0xDBFF, 0xDFFF}),
        };
        for (String s : strictCorpus) {
            int expectedBytes = s.getBytes(java.nio.charset.StandardCharsets.UTF_8).length;
            check(n.nativeUtf8Len(s) == expectedBytes, "utf8Len mismatch for len=" + s.length());
            String echoed = n.nativeUtf8Echo(s);
            check(s.equals(echoed), "utf8Echo roundtrip mismatch for len=" + s.length());
        }

        // Unpaired surrogates: REJECTED in strict API, round-tripped in IME WTF-8 API
        String loneHigh = "A\uD800B";
        String loneLow = "A\uDC00B";
        for (String bad : new String[]{loneHigh, loneLow}) {
            boolean threw = false;
            try {
                n.nativeUtf8Echo(bad);
            } catch (IllegalArgumentException ex) {
                threw = true;
            }
            check(threw, "strict mode rejected unpaired surrogate");
            String imeEcho = n.nativeUtf8ImeEcho(bad);
            check(Arrays.equals(bad.toCharArray(), imeEcho.toCharArray()), "IME mode round-tripped unpaired surrogate");
        }

        // --- A4-03: ByteArray region operations ---
        check(n.nativeByteSum(new byte[0]) == 0L, "empty byte array");
        check(n.nativeByteSum(new byte[]{1, 2, 3, 4, 10}) == 20L, "byte array sum");

        // --- A4-03/04: Direct ByteBuffer validation ---
        ByteBuffer direct = ByteBuffer.allocateDirect(16).order(ByteOrder.nativeOrder());
        for (int i = 0; i < 16; ++i) direct.put(i, (byte) i);
        int xorSum = n.nativeBufXor(direct, 0x05);
        int expectedXor = 0;
        for (int i = 0; i < 16; ++i) {
            int v = (i ^ 0x05) & 0xFF;
            check((direct.get(i) & 0xFF) == v, "direct buffer xor byte " + i);
            expectedXor += v;
        }
        check(xorSum == expectedXor, "direct buffer xor sum");

        ByteBuffer heap = ByteBuffer.allocate(16);
        boolean rejectedHeap = false;
        try {
            n.nativeBufXor(heap, 1);
        } catch (IllegalArgumentException ex) {
            rejectedHeap = true;
        }
        check(rejectedHeap, "non-direct heap ByteBuffer rejected");

        // --- A4-04: Negative cases (pending exception, missing method, wrong class, forged/stale/wrong session) ---
        int pendMask = 0;
        boolean sawOriginalExc = false;
        try {
            pendMask = testPendingException();
        } catch (IllegalStateException ex) {
            sawOriginalExc = "original-pending-exc".equals(ex.getMessage());
        }
        check(sawOriginalExc, "pending exception preserved intact without double-throw or clear");

        check(testBadRegistrations() == 3, "bad class and missing method RegisterNatives rejected");
        check(testSessionNegatives() == (1 | 2 | 4 | 8 | 16 | 32), "session forged/wrong/closed/stale rejected");

        // --- A4-05: 1,000,000 scalar calls + 10,000 reference-bearing calls with counter audit ---
        resetRefCounters();
        long acc = 0;
        for (int i = 0; i < 1_000_000; ++i) {
            acc += n.nativeTotal(i & 0xFF, 3L);
        }
        check(acc > 0, "1M scalar calls completed");

        String refSample = "agni-ref-\u0000-\uD83D\uDE80-\u4e2d";
        for (int i = 0; i < 10_000; ++i) {
            String out = refFrameEcho(refSample);
            if (!refSample.equals(out)) {
                throw new AssertionError("refFrameEcho mismatch at " + i);
            }
        }
        long[] c1 = getRefCounters();
        check(c1[0] == 10_000L && c1[1] == 10_000L, "local frames balanced: " + c1[0] + "/" + c1[1]);
        check(c1[2] == c1[3], "global refs balanced: " + c1[2] + "/" + c1[3]);

        // --- A4-06: Native worker thread attach/detach guard stress ---
        resetRefCounters();
        int okWorkers = testWorkerAttach(8);
        check(okWorkers == 8, "all 8 native worker threads attached & executed");
        long[] c2 = getRefCounters();
        check(c2[4] == 8L && c2[5] == 8L, "worker attach/detach balanced: " + c2[4] + "/" + c2[5]);
        check(c2[0] == 8L && c2[1] == 8L, "worker local frames balanced: " + c2[0] + "/" + c2[1]);

        System.out.println("A4_JVM_XCHECK_STRESS: PASS");
    }
}
