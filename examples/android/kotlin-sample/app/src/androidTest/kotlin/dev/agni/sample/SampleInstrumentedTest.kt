package dev.agni.sample

import androidx.test.ext.junit.runners.AndroidJUnit4
import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith
import java.nio.charset.StandardCharsets
import java.util.concurrent.atomic.AtomicBoolean

@RunWith(AndroidJUnit4::class)
class SampleInstrumentedTest {
    @Test
    fun agniTotalComputesAndDetectsErrors() {
        val ok = SampleCore.computeTotal("4", "250")
        assertEquals(TotalOutcome.Ok(1000L), ok)

        val neg = SampleCore.computeTotal("-1", "100")
        assertTrue(neg is TotalOutcome.InvalidInput)

        val invalid = SampleCore.computeTotal("abc", "100")
        assertTrue(invalid is TotalOutcome.InvalidInput)

        val overflow = SampleCore.computeTotal(Long.MAX_VALUE.toString(), "2")
        assertTrue(overflow is TotalOutcome.Overflow)
    }

    @Test
    fun agniTransformPreservesEmojiCombiningAndNul() {
        val inputBytes = byteArrayOf(
            'a'.code.toByte(),
            0x00,
            'e'.code.toByte(), 0xCC.toByte(), 0x81.toByte(), // combining acute accent
            0xF0.toByte(), 0x9F.toByte(), 0x9A.toByte(), 0x80.toByte(), // rocket emoji
            'z'.code.toByte(),
        )
        val expected = byteArrayOf(
            'A'.code.toByte(),
            0x00,
            'E'.code.toByte(), 0xCC.toByte(), 0x81.toByte(),
            0xF0.toByte(), 0x9F.toByte(), 0x9A.toByte(), 0x80.toByte(),
            'Z'.code.toByte(),
        )
        val res = SampleCore.transformBytes(inputBytes, AtomicBoolean(false))
        assertTrue(res is TransformOutcome.Ok)
        assertArrayEquals(expected, (res as TransformOutcome.Ok).outputBytes)
    }

    @Test
    fun agniTransformHonorsCancellation() {
        val flag = AtomicBoolean(true)
        val res = SampleCore.transformUtf8("hello", flag)
        assertEquals(TransformOutcome.Cancelled, res)
    }

    @Test
    fun agniTransformEmptyStringRoundTrips() {
        val res = SampleCore.transformBytes(ByteArray(0), AtomicBoolean(false))
        assertTrue(res is TransformOutcome.Ok)
        assertEquals("", String((res as TransformOutcome.Ok).outputBytes, StandardCharsets.UTF_8))
    }
}
