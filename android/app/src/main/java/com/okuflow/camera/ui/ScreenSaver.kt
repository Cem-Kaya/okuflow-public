package com.okuflow.camera.ui

import android.os.SystemClock
import android.view.Window
import android.view.WindowManager
import android.view.accessibility.AccessibilityManager
import androidx.activity.compose.BackHandler
import androidx.activity.compose.LocalActivity
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.gestures.awaitEachGesture
import androidx.compose.foundation.gestures.awaitFirstDown
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.offset
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveableStateHolder
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.pointer.PointerEventPass
import androidx.compose.ui.input.pointer.PointerEventType
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalView
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.semantics.contentDescription
import androidx.compose.ui.semantics.onClick
import androidx.compose.ui.semantics.semantics
import androidx.compose.ui.unit.IntOffset
import androidx.compose.ui.unit.dp
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.compose.LocalLifecycleOwner
import com.okuflow.camera.R
import kotlin.math.roundToInt
import kotlin.random.Random
import kotlinx.coroutines.delay

private val SCREEN_SAVER_ICON_SIZE = 64.dp
private const val CONTENT_STATE_KEY = "app"

/**
 * Burn-in protection. The app keeps the screen on, so after
 * [ScreenSaverMotion.IDLE_MS] without a touch or a change of [wakeKey] (a new
 * setup step, streaming starting, a problem) [content] leaves the screen and
 * only the OkuFlow icon drifts over black. The system bars hide and the screen
 * dims. A touch, Back, or returning to the app brings everything back.
 *
 * Only the visible UI is swapped out: the caller keeps the effects that run
 * the camera service outside [content], so streaming carries on. Saved UI
 * state (an open panel, a scroll position) survives the swap. With TalkBack's
 * touch exploration on, the saver never starts: TalkBack navigation does not
 * reach the app as touches.
 */
@Composable
fun ScreenSaverHost(wakeKey: Any?, content: @Composable () -> Unit) {
    val touchExploration = rememberTouchExplorationEnabled()
    var lastTouchMs by remember { mutableLongStateOf(SystemClock.uptimeMillis()) }
    var saving by remember { mutableStateOf(false) }
    fun wake() {
        saving = false
        lastTouchMs = SystemClock.uptimeMillis()
    }

    LaunchedEffect(wakeKey) { wake() }
    val lifecycle = LocalLifecycleOwner.current.lifecycle
    DisposableEffect(lifecycle) {
        val observer = LifecycleEventObserver { _, event -> if (event == Lifecycle.Event.ON_RESUME) wake() }
        lifecycle.addObserver(observer)
        onDispose { lifecycle.removeObserver(observer) }
    }
    // One timer per touch; it ends when the saver shows, so nothing ticks while idle.
    LaunchedEffect(lastTouchMs, saving, touchExploration) {
        if (!saving && !touchExploration) {
            delay(lastTouchMs + ScreenSaverMotion.IDLE_MS - SystemClock.uptimeMillis())
            saving = true
        }
    }

    val savedState = rememberSaveableStateHolder()
    Box(
        Modifier.fillMaxSize().pointerInput(Unit) {
            // Watch every touch before the UI handles it, without consuming it.
            awaitPointerEventScope {
                while (true) {
                    val type = awaitPointerEvent(PointerEventPass.Initial).type
                    if (type == PointerEventType.Press || type == PointerEventType.Release)
                        lastTouchMs = SystemClock.uptimeMillis()
                }
            }
        },
    ) {
        if (saving && !touchExploration) {
            ScreenSaver(onWake = ::wake)
        } else {
            savedState.SaveableStateProvider(CONTENT_STATE_KEY) { content() }
        }
    }
}

/**
 * Black screen with the icon drifting at about 1 cm per 30 s. Black pixels are
 * off on OLED screens, the screen is dimmed, and the icon moves in
 * [ScreenSaverMotion.STEP_MS] steps instead of every frame, so the saver
 * costs little battery.
 */
@Composable
private fun ScreenSaver(onWake: () -> Unit) {
    val window = LocalActivity.current?.window
    val view = LocalView.current
    DisposableEffect(window, view) {
        // The status and navigation bars never move: hide them too.
        val bars = window?.let { WindowCompat.getInsetsController(it, view) }
        bars?.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        bars?.hide(WindowInsetsCompat.Type.systemBars())
        window?.setScreenBrightness(ScreenSaverMotion.DIM_BRIGHTNESS)
        onDispose {
            bars?.show(WindowInsetsCompat.Type.systemBars())
            window?.setScreenBrightness(WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE)
        }
    }
    BackHandler(onBack = onWake)
    val currentOnWake by rememberUpdatedState(onWake)

    val startMs = remember { SystemClock.uptimeMillis() }
    var nowMs by remember { mutableLongStateOf(startMs) }
    LaunchedEffect(Unit) {
        while (true) {
            delay(ScreenSaverMotion.STEP_MS)
            nowMs = SystemClock.uptimeMillis()
        }
    }
    // A random start and direction, so the icon does not trace the same path each time.
    val start = remember { floatArrayOf(Random.nextFloat(), Random.nextFloat()) }
    val direction = remember {
        floatArrayOf(if (Random.nextBoolean()) 1f else -1f, if (Random.nextBoolean()) 1f else -1f)
    }
    val appName = stringResource(R.string.app_name)
    BoxWithConstraints(
        Modifier.fillMaxSize().background(Color.Black)
            .pointerInput(Unit) {
                awaitEachGesture {
                    awaitFirstDown(requireUnconsumed = false)
                    currentOnWake()
                }
            }
            .semantics {
                contentDescription = appName
                onClick { currentOnWake(); true }
            },
    ) {
        val width = constraints.maxWidth
        val height = constraints.maxHeight
        Image(
            painterResource(R.drawable.ic_screen_saver),
            contentDescription = null,
            modifier = Modifier.size(SCREEN_SAVER_ICON_SIZE).offset {
                // Read in the placement phase: each step only moves the icon,
                // without recomposing.
                val icon = SCREEN_SAVER_ICON_SIZE.roundToPx()
                val rangeX = (width - icon).toFloat()
                val rangeY = (height - icon).toFloat()
                val travel = ScreenSaverMotion.axisTravel(nowMs - startMs).dp.toPx()
                IntOffset(
                    ScreenSaverMotion.bounce(start[0] * 2f * rangeX + direction[0] * travel, rangeX).roundToInt(),
                    ScreenSaverMotion.bounce(start[1] * 2f * rangeY + direction[1] * travel, rangeY).roundToInt(),
                )
            },
        )
    }
}

private fun Window.setScreenBrightness(value: Float) {
    attributes = attributes.apply { screenBrightness = value }
}

@Composable
private fun rememberTouchExplorationEnabled(): Boolean {
    val context = LocalContext.current
    val manager = remember(context) { context.getSystemService(AccessibilityManager::class.java) }
    var enabled by remember(manager) { mutableStateOf(manager?.isTouchExplorationEnabled == true) }
    DisposableEffect(manager) {
        val listener = AccessibilityManager.TouchExplorationStateChangeListener { enabled = it }
        manager?.addTouchExplorationStateChangeListener(listener)
        onDispose { manager?.removeTouchExplorationStateChangeListener(listener) }
    }
    return enabled
}
