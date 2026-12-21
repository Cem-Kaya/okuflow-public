package com.okuflow.camera.ui

import kotlin.math.sqrt
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class ScreenSaverMotionTest {
    @Test
    fun movesAboutOneCentimetreEveryThirtySeconds() {
        // 1 cm is 160 / 2.54 dp; the icon travels it diagonally.
        val oneCentimetreDp = 160f / 2.54f
        val perAxis = ScreenSaverMotion.axisTravel(30_000L)
        assertEquals(oneCentimetreDp, perAxis * sqrt(2f), 0.01f)
        assertEquals(oneCentimetreDp / 2f, ScreenSaverMotion.axisTravel(15_000L) * sqrt(2f), 0.01f)
    }

    @Test
    fun stepsStaySmall() {
        // About 1 dp per redraw: no visible jumps.
        val step = ScreenSaverMotion.axisTravel(ScreenSaverMotion.STEP_MS) * sqrt(2f)
        assertTrue("step $step dp", step in 0.5f..1.5f)
    }

    @Test
    fun bouncesOffBothEnds() {
        val range = 100f
        assertEquals(0f, ScreenSaverMotion.bounce(0f, range), 0.001f)
        assertEquals(40f, ScreenSaverMotion.bounce(40f, range), 0.001f)
        assertEquals(100f, ScreenSaverMotion.bounce(100f, range), 0.001f)
        assertEquals(95f, ScreenSaverMotion.bounce(105f, range), 0.001f)
        assertEquals(5f, ScreenSaverMotion.bounce(195f, range), 0.001f)
        assertEquals(5f, ScreenSaverMotion.bounce(205f, range), 0.001f)
        // Moving the other way reflects off the start edge.
        assertEquals(5f, ScreenSaverMotion.bounce(-5f, range), 0.001f)
        assertEquals(95f, ScreenSaverMotion.bounce(-105f, range), 0.001f)
    }

    @Test
    fun alwaysInsideTheFreeSpace() {
        for (range in listOf(1f, 37.5f, 640f, 2208f)) {
            var travelled = -10_000f
            while (travelled < 10_000f) {
                val position = ScreenSaverMotion.bounce(travelled, range)
                assertTrue("$travelled in $range -> $position", position in 0f..range)
                travelled += 13.7f
            }
        }
    }

    @Test
    fun iconLargerThanTheAreaStaysAtTheStart() {
        assertEquals(0f, ScreenSaverMotion.bounce(50f, 0f), 0f)
        assertEquals(0f, ScreenSaverMotion.bounce(50f, -20f), 0f)
    }

    @Test
    fun dimsAndWaitsAMinute() {
        assertEquals(60_000L, ScreenSaverMotion.IDLE_MS)
        assertTrue(ScreenSaverMotion.DIM_BRIGHTNESS > 0f && ScreenSaverMotion.DIM_BRIGHTNESS < 0.1f)
    }
}
