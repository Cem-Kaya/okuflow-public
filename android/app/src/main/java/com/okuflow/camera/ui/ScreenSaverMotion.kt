package com.okuflow.camera.ui

import kotlin.math.sqrt

/**
 * Screen-saver timing and motion. The icon drifts diagonally and bounces off
 * each edge, at about one centimetre every 30 seconds. A position is a pure
 * function of elapsed time, so redraws can be sparse, and a resized window
 * (rotation, a foldable opening) keeps the icon inside it.
 */
internal object ScreenSaverMotion {
    /** No touch and no status change for this long shows the screen saver. */
    const val IDLE_MS = 60_000L

    /** One centimetre per 30 seconds: a dp is 1/160 inch and an inch is 2.54 cm. */
    const val SPEED_DP_PER_SECOND = 160f / 2.54f / 30f

    /**
     * Time between position updates. At this speed the icon moves about 1 dp
     * per step: smooth to the eye, and the screen redraws only twice a second.
     */
    const val STEP_MS = 500L

    /** Screen brightness while the saver shows: near the lowest the screen allows. */
    const val DIM_BRIGHTNESS = 0.02f

    /**
     * Position on one axis after moving [travelled] from 0 within [range], the
     * free space (area size minus icon size), reflecting at both ends.
     */
    fun bounce(travelled: Float, range: Float): Float {
        if (range <= 0f) return 0f
        val period = 2f * range
        val phase = ((travelled % period) + period) % period
        return if (phase <= range) phase else period - phase
    }

    /** Distance moved along each axis after [elapsedMs], travelling at 45 degrees. */
    fun axisTravel(elapsedMs: Long, speedPerSecond: Float = SPEED_DP_PER_SECOND): Float =
        speedPerSecond / sqrt(2f) * (elapsedMs / 1000f)
}
