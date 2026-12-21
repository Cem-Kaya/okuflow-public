package com.okuflow.camera.update

import org.junit.Assert.assertEquals
import org.junit.Test

class PlayUpdatePolicyTest {
    private val pending = PlayUpdateReport(updateAvailable = true, immediateAllowed = true, updateInProgress = false)
    private val current = PlayUpdateReport(updateAvailable = false, immediateAllowed = false, updateInProgress = false)
    private val started = PlayUpdateReport(updateAvailable = false, immediateAllowed = true, updateInProgress = true)

    @Test
    fun bannerNeedsPendingUpdateAndInternet() {
        assertEquals(PlayUpdateDecision.ShowBanner, PlayUpdatePolicy.decide(pending, online = true))
        assertEquals(PlayUpdateDecision.Hide, PlayUpdatePolicy.decide(pending, online = false))
        assertEquals(PlayUpdateDecision.Hide, PlayUpdatePolicy.decide(current, online = true))
        assertEquals(PlayUpdateDecision.Hide, PlayUpdatePolicy.decide(current, online = false))
    }

    @Test
    fun noPlayAnswerHidesBanner() {
        // Sideloaded or debug builds, or Google Play unavailable.
        assertEquals(PlayUpdateDecision.Hide, PlayUpdatePolicy.decide(null, online = true))
    }

    @Test
    fun startedUpdateResumesWithoutBanner() {
        assertEquals(PlayUpdateDecision.ResumeUpdate, PlayUpdatePolicy.decide(started, online = true))
        assertEquals(PlayUpdateDecision.ResumeUpdate, PlayUpdatePolicy.decide(started, online = false))
    }

    @Test
    fun buttonUsesGooglePlayUpdateScreenWhenAllowed() {
        assertEquals(PlayUpdateRoute.InAppUpdate, PlayUpdatePolicy.route(pending))
        assertEquals(PlayUpdateRoute.PlayListing, PlayUpdatePolicy.route(pending.copy(immediateAllowed = false)))
        assertEquals(PlayUpdateRoute.PlayListing, PlayUpdatePolicy.route(null))
    }

    @Test
    fun listingLinksNameThisApp() {
        assertEquals("market://details?id=com.okuflow", PlayUpdatePolicy.marketUri("com.okuflow"))
        assertEquals("https://play.google.com/store/apps/details?id=com.okuflow", PlayUpdatePolicy.webUri("com.okuflow"))
        assertEquals("com.android.vending", PlayUpdatePolicy.PLAY_STORE_PACKAGE)
    }
}
