package com.okuflow.camera.update

import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.net.Uri
import androidx.activity.result.ActivityResultLauncher
import androidx.activity.result.IntentSenderRequest
import com.google.android.play.core.appupdate.AppUpdateInfo
import com.google.android.play.core.appupdate.AppUpdateManager
import com.google.android.play.core.appupdate.AppUpdateManagerFactory
import com.google.android.play.core.appupdate.AppUpdateOptions
import com.google.android.play.core.install.model.AppUpdateType
import com.google.android.play.core.install.model.UpdateAvailability
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Asks the Google Play app on this phone whether a newer OkuFlow Camera is
 * published. The app itself has no INTERNET permission; Google Play does its
 * own network work. Builds not installed from Google Play report no update.
 */
class PlayUpdateController(context: Context) {
    private val appContext = context.applicationContext
    private val manager: AppUpdateManager = AppUpdateManagerFactory.create(appContext)
    private val banner = MutableStateFlow(false)
    private var latest: AppUpdateInfo? = null

    val bannerVisible: StateFlow<Boolean> = banner.asStateFlow()

    /** Re-reads Google Play's answer; call each time the screen is resumed. */
    fun refresh(launcher: ActivityResultLauncher<IntentSenderRequest>) {
        manager.appUpdateInfo
            .addOnSuccessListener { info ->
                latest = info
                when (PlayUpdatePolicy.decide(report(info), isOnline(appContext))) {
                    PlayUpdateDecision.ShowBanner -> banner.value = true
                    PlayUpdateDecision.Hide -> banner.value = false
                    PlayUpdateDecision.ResumeUpdate -> {
                        banner.value = false
                        startInAppUpdate(info, launcher)
                    }
                }
            }
            .addOnFailureListener {
                latest = null
                banner.value = false
            }
    }

    /** The banner's button: Google Play's update screen, or the store listing. */
    fun update(context: Context, launcher: ActivityResultLauncher<IntentSenderRequest>) {
        val info = latest
        // Google Play accepts each AppUpdateInfo once; the next resume fetches a fresh one.
        latest = null
        val started = info != null &&
            PlayUpdatePolicy.route(report(info)) == PlayUpdateRoute.InAppUpdate &&
            startInAppUpdate(info, launcher)
        if (!started) openPlayListing(context)
    }

    private fun startInAppUpdate(info: AppUpdateInfo, launcher: ActivityResultLauncher<IntentSenderRequest>): Boolean =
        runCatching {
            manager.startUpdateFlowForResult(info, launcher, AppUpdateOptions.newBuilder(AppUpdateType.IMMEDIATE).build())
        }.getOrDefault(false)

    private fun report(info: AppUpdateInfo) = PlayUpdateReport(
        updateAvailable = info.updateAvailability() == UpdateAvailability.UPDATE_AVAILABLE,
        immediateAllowed = info.isUpdateTypeAllowed(AppUpdateType.IMMEDIATE),
        updateInProgress = info.updateAvailability() == UpdateAvailability.DEVELOPER_TRIGGERED_UPDATE_IN_PROGRESS,
    )

    companion object {
        /** A validated connection, so Google Play can actually download the update. */
        fun isOnline(context: Context): Boolean {
            val connectivity = context.getSystemService(ConnectivityManager::class.java) ?: return false
            val capabilities = connectivity.getNetworkCapabilities(connectivity.activeNetwork) ?: return false
            return capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET) &&
                capabilities.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
        }

        fun openPlayListing(context: Context) {
            val packageName = context.packageName
            val store = Intent(Intent.ACTION_VIEW, Uri.parse(PlayUpdatePolicy.marketUri(packageName)))
                .setPackage(PlayUpdatePolicy.PLAY_STORE_PACKAGE).addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            val web = Intent(Intent.ACTION_VIEW, Uri.parse(PlayUpdatePolicy.webUri(packageName)))
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
            for (intent in listOf(store, web)) {
                try {
                    context.startActivity(intent)
                    return
                } catch (_: ActivityNotFoundException) {
                }
            }
        }
    }
}
