package com.okuflow.camera.update

/** What Google Play reported about this install, reduced to what the banner needs. */
data class PlayUpdateReport(
    val updateAvailable: Boolean,
    val immediateAllowed: Boolean,
    /** An in-app update the user already started is still running in Google Play. */
    val updateInProgress: Boolean,
)

enum class PlayUpdateDecision { Hide, ShowBanner, ResumeUpdate }

enum class PlayUpdateRoute { InAppUpdate, PlayListing }

/**
 * The banner appears only when Google Play reports a pending update and the
 * phone has a validated internet connection. An update the user started is
 * resumed whatever the connection, as Google Play recommends.
 */
object PlayUpdatePolicy {
    const val PLAY_STORE_PACKAGE = "com.android.vending"

    fun decide(report: PlayUpdateReport?, online: Boolean): PlayUpdateDecision = when {
        report == null -> PlayUpdateDecision.Hide
        report.updateInProgress -> PlayUpdateDecision.ResumeUpdate
        report.updateAvailable && online -> PlayUpdateDecision.ShowBanner
        else -> PlayUpdateDecision.Hide
    }

    /** Google Play's own update screen when it allows one, otherwise the store listing. */
    fun route(report: PlayUpdateReport?): PlayUpdateRoute =
        if (report?.immediateAllowed == true) PlayUpdateRoute.InAppUpdate else PlayUpdateRoute.PlayListing

    fun marketUri(packageName: String) = "market://details?id=$packageName"

    fun webUri(packageName: String) = "https://play.google.com/store/apps/details?id=$packageName"
}
