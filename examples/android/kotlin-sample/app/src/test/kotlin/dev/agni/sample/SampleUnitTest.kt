package dev.agni.sample

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class SampleUnitTest {
    @Test
    fun stateDefaultsAreValid() {
        val state = SampleState()
        assertEquals("3", state.quantityInput)
        assertEquals("499", state.priceCentsInput)
        assertTrue(state.transformInput.contains("\uD83D\uDE80"))
    }
}
