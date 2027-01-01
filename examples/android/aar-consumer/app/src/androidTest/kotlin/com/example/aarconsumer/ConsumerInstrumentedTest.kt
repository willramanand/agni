package com.example.aarconsumer

import androidx.test.ext.junit.runners.AndroidJUnit4
import dev.agni.sample.lib.AgniSampleLib
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith

@RunWith(AndroidJUnit4::class)
class ConsumerInstrumentedTest {
    @Test
    fun callsPublishedAarAfterR8Shrinking() {
        assertEquals(1393L, AgniSampleLib.checkedTotal(7L, 199L).getOrThrow())
        assertTrue(AgniSampleLib.checkedTotal(-1L, 10L).isFailure)
        assertTrue(AgniSampleLib.checkedTotal(Long.MAX_VALUE, 2L).isFailure)
    }
}
