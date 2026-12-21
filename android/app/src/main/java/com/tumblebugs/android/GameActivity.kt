package com.tumblebugs.android

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.util.TypedValue
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.widget.TextView
import java.io.File
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.roundToInt

class GameActivity : Activity(), SurfaceHolder.Callback {

    companion object {
        private var nativeLoaded = false
        private var nativeLoadError: String? = null

        init {
            try {
                System.loadLibrary("tumblebugs")
                nativeLoaded = true
            } catch (t: Throwable) {
                nativeLoadError = t.toString()
            }
        }

        private const val GAME_W = 1024
        private const val GAME_H = 768

        private const val BTN_LEFT = 0
        private const val BTN_RIGHT = 1

        private const val VK_BACK = 0x08
        private const val VK_RETURN = 0x0D
        private const val VK_ESCAPE = 0x1B
        private const val VK_SPACE = 0x20
        private const val VK_P = 0x50

        // Top HUD strip (x3 | EXTRA | progress | score | ROUND | MENU)
        private const val TOP_HUD_HEIGHT_GAME_PX = 62
        private const val CANCEL_ZONE_GAME_PX = 56
        private const val RETICLE_DELAY_MS = 75L
    }

    private external fun nativeStartGame(
        assetManager: android.content.res.AssetManager,
        saveDir: String,
        surfW: Int,
        surfH: Int,
        aspectFill: Boolean
    )
    private external fun nativeSurfaceCreated(surface: Surface, width: Int, height: Int)
    private external fun nativeSurfaceChanged(width: Int, height: Int)
    private external fun nativeSurfaceDestroyed()
    private external fun nativeSetPaused(paused: Boolean)
    private external fun nativeSetAspectFill(fill: Boolean)
    private external fun nativeSetHideCursor(hide: Boolean)
    private external fun nativeSendMouseMove(gx: Int, gy: Int, flags: Int)
    private external fun nativeSendMouseButton(btn: Int, down: Boolean, gx: Int, gy: Int)
    private external fun nativeTapMouseButton(btn: Int, gx: Int, gy: Int)
    private external fun nativeSendKey(vk: Int, down: Boolean, ch: Int)
    private external fun nativeFrameCount(): Long
    private external fun nativeIsInMenu(): Boolean
    private external fun nativeIsMainMenuVisible(): Boolean
    private external fun nativeIsTextInputActive(): Boolean
    private external fun nativeFlushSaves()
    private external fun nativeRequestQuit()

    private lateinit var rootFrame: FrameLayout
    private lateinit var surfaceView: GameSurfaceView
    private lateinit var aimOverlay: AimOverlayView
    private lateinit var watermarkView: TextView
    private lateinit var saveDir: File

    private val uiHandler = Handler(Looper.getMainLooper())
    private var gameStarted = false
    private var inMenu = true
    private var mainMenuVisible = false
    private var textInputActive = false
    private var exitDialog: AlertDialog? = null

    // Seamless 1:1 touch state machine
    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var touchDownViewX = 0f
    private var touchDownViewY = 0f
    private var touchMovedPastSlop = false
    private var touchDirectPassthrough = false
    private var touchCancelled = false
    private var swappedThisGesture = false
    private var reticleVisible = false
    private var lastGameX = GAME_W / 2
    private var lastGameY = GAME_H / 2

    private val density: Float get() = resources.displayMetrics.density

    private val showReticleRunnable = Runnable {
        if (activePointerId != MotionEvent.INVALID_POINTER_ID && !touchDirectPassthrough && !inMenu) {
            reticleVisible = true
            aimOverlay.updateAim(touchDownViewX, touchDownViewY, isCancelled = false)
        }
    }

    private val statePollRunnable = object : Runnable {
        override fun run() {
            if (gameStarted) {
                val nowInMenu = runCatching { nativeIsInMenu() }.getOrDefault(true)
                val nowMainMenu = runCatching { nativeIsMainMenuVisible() }.getOrDefault(false)
                val nowTextActive = runCatching { nativeIsTextInputActive() }.getOrDefault(false)
                inMenu = nowInMenu
                if (nowMainMenu != mainMenuVisible) {
                    mainMenuVisible = nowMainMenu
                    updateWatermarkVisibility(nowMainMenu)
                }
                if (nowTextActive != textInputActive) {
                    textInputActive = nowTextActive
                    if (nowTextActive) {
                        showSoftKeyboard()
                    } else {
                        hideSoftKeyboard()
                        applyImmersiveMode()
                    }
                }
            }
            uiHandler.postDelayed(this, 150L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        saveDir = File(filesDir, "saves").apply { mkdirs() }

        if (!nativeLoaded) {
            AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Tumblebugs Native Library Error")
                .setMessage("Failed to load libtumblebugs.so:\n${nativeLoadError ?: "unknown error"}")
                .setCancelable(false)
                .setPositiveButton("Close") { _, _ -> finish() }
                .show()
            return
        }

        rootFrame = FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
        }

        surfaceView = GameSurfaceView(this).apply {
            holder.addCallback(this@GameActivity)
            setOnTouchListener { _, ev -> handleTouch(ev) }
            onImeChar = { code -> sendKeyPulse(if (code in 'a'.code..'z'.code) code - 32 else code, code) }
            onImeBackspace = { sendKeyPulse(VK_BACK, 8) }
            onImeEnter = {
                sendKeyPulse(VK_RETURN, 13)
                hideSoftKeyboard()
                applyImmersiveMode()
            }
        }

        aimOverlay = AimOverlayView(this)
        watermarkView = createWatermarkView()

        val match = FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.MATCH_PARENT
        )
        rootFrame.addView(surfaceView, match)
        rootFrame.addView(aimOverlay, match)

        val wmLp = FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM or Gravity.START
        ).apply {
            marginStart = (14f * density).roundToInt()
            bottomMargin = (5f * density).roundToInt()
        }
        rootFrame.addView(watermarkView, wmLp)

        setContentView(rootFrame)
        applyImmersiveMode()
        uiHandler.postDelayed(statePollRunnable, 300L)
    }

    private fun createWatermarkView(): TextView {
        @Suppress("DEPRECATION")
        val rawVer = runCatching {
            packageManager.getPackageInfo(packageName, 0).versionName
        }.getOrNull().orEmpty().ifBlank { "1.0" }
        val verLabel = if (rawVer.startsWith("v", ignoreCase = true)) rawVer else "v$rawVer"

        val padH = (7f * density).roundToInt()
        val padV = (2f * density).roundToInt()
        val bg = GradientDrawable().apply {
            shape = GradientDrawable.RECTANGLE
            cornerRadius = 10f * density
            setColor(0x4D081208)
        }
        return TextView(this).apply {
            text = "$verLabel \u2022 xnote12"
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = Typeface.create(Typeface.SANS_SERIF, Typeface.BOLD)
            setTextColor(0xDCFFFDF5.toInt())
            setShadowLayer(3f * density, 0f, 1f * density, 0xCC000000.toInt())
            background = bg
            setPadding(padH, padV, padH, padV)
            isClickable = false
            isFocusable = false
            isLongClickable = false
            importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_NO
            alpha = 0f
            visibility = View.GONE
        }
    }

    private fun updateWatermarkVisibility(show: Boolean) {
        watermarkView.animate().cancel()
        if (show) {
            watermarkView.visibility = View.VISIBLE
            watermarkView.animate().alpha(1f).setDuration(180L).start()
        } else {
            watermarkView.animate()
                .alpha(0f)
                .setDuration(140L)
                .withEndAction {
                    if (!mainMenuVisible) watermarkView.visibility = View.GONE
                }
                .start()
        }
    }

    // ==================== Direct Native IME Keyboard ====================

    private fun showSoftKeyboard() {
        surfaceView.requestFocus()
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        imm.showSoftInput(surfaceView, InputMethodManager.SHOW_IMPLICIT)
    }

    private fun hideSoftKeyboard() {
        val imm = getSystemService(Context.INPUT_METHOD_SERVICE) as? InputMethodManager ?: return
        imm.hideSoftInputFromWindow(surfaceView.windowToken, 0)
    }

    private fun sendKeyPulse(vk: Int, ch: Int) {
        if (!gameStarted) return
        nativeSendKey(vk, true, ch)
        nativeSendKey(vk, false, 0)
    }

    // ==================== Seamless 1:1 Fullscreen Touch Controls ====================

    private fun viewToGameCoords(vx: Float, vy: Float): Pair<Int, Int> {
        val w = surfaceView.width.coerceAtLeast(1).toFloat()
        val h = surfaceView.height.coerceAtLeast(1).toFloat()
        val gx = ((vx / w) * GAME_W).roundToInt().coerceIn(0, GAME_W - 1)
        val gy = ((vy / h) * GAME_H).roundToInt().coerceIn(0, GAME_H - 1)
        return gx to gy
    }

    private fun handleTouch(ev: MotionEvent): Boolean {
        if (!gameStarted) return true

        val action = ev.actionMasked
        val idx = ev.actionIndex
        val pid = ev.getPointerId(idx)

        // Two-finger tap anywhere in gameplay -> instant RMB bug swap without disturbing aim
        if (action == MotionEvent.ACTION_POINTER_DOWN) {
            if (!inMenu && activePointerId != MotionEvent.INVALID_POINTER_ID && ev.pointerCount == 2) {
                swappedThisGesture = true
                rootFrame.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                // Pass (-1, -1) so RMB fires at Tumble's exact current aim without moving cursor
                nativeTapMouseButton(BTN_RIGHT, -1, -1)
            }
            return true
        }

        if (action == MotionEvent.ACTION_DOWN) {
            uiHandler.removeCallbacks(showReticleRunnable)
            activePointerId = pid
            touchDownViewX = ev.getX(idx)
            touchDownViewY = ev.getY(idx)
            touchMovedPastSlop = false
            touchCancelled = false
            swappedThisGesture = false
            reticleVisible = false

            val (gx, gy) = viewToGameCoords(touchDownViewX, touchDownViewY)
            lastGameX = gx
            lastGameY = gy

            // If an in-game text input box is active and user taps inside its edit strip, toggle keyboard directly
            if (textInputActive && gy in 340..445 && gx in 240..780) {
                showSoftKeyboard()
            }

            // Menus, pause/options dialogs, and top HUD strip (MENU button) use direct press/drag/release
            touchDirectPassthrough = inMenu || (gy < TOP_HUD_HEIGHT_GAME_PX)

            if (touchDirectPassthrough) {
                nativeSendMouseButton(BTN_LEFT, true, gx, gy)
                aimOverlay.hide()
            } else {
                // Gameplay: immediately aim Tumble at exact 1:1 point; show reticle only on hold/drag
                nativeSendMouseMove(gx, gy, 0)
                uiHandler.postDelayed(showReticleRunnable, RETICLE_DELAY_MS)
            }
            return true
        }

        if (action == MotionEvent.ACTION_MOVE) {
            val pIdx = ev.findPointerIndex(activePointerId)
            if (pIdx < 0) return true

            val slopPx = 8f * density
            val curX = ev.getX(pIdx)
            val curY = ev.getY(pIdx)
            if (!touchMovedPastSlop && hypot((curX - touchDownViewX).toDouble(), (curY - touchDownViewY).toDouble()) > slopPx) {
                touchMovedPastSlop = true
                if (!touchDirectPassthrough) {
                    uiHandler.removeCallbacks(showReticleRunnable)
                    reticleVisible = true
                }
            }

            // Replay high-rate 120-240 Hz historical touch samples for silky aiming & slider dragging
            val moveFlags = if (touchDirectPassthrough) 1 else 0
            for (h in 0 until ev.historySize) {
                val (hx, hy) = viewToGameCoords(ev.getHistoricalX(pIdx, h), ev.getHistoricalY(pIdx, h))
                nativeSendMouseMove(hx, hy, moveFlags)
            }

            val (gx, gy) = viewToGameCoords(curX, curY)
            lastGameX = gx
            lastGameY = gy
            nativeSendMouseMove(gx, gy, moveFlags)

            if (!touchDirectPassthrough && reticleVisible) {
                touchCancelled = touchMovedPastSlop && (gy < CANCEL_ZONE_GAME_PX)
                aimOverlay.updateAim(curX, curY, isCancelled = touchCancelled)
            }
            return true
        }

        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_CANCEL) {
            if (activePointerId == MotionEvent.INVALID_POINTER_ID || pid != activePointerId) {
                return true
            }
            uiHandler.removeCallbacks(showReticleRunnable)

            val pIdx = ev.findPointerIndex(activePointerId)
            val upX = if (pIdx >= 0) ev.getX(pIdx) else touchDownViewX
            val upY = if (pIdx >= 0) ev.getY(pIdx) else touchDownViewY
            val (gx, gy) = viewToGameCoords(upX, upY)
            lastGameX = gx
            lastGameY = gy

            val cancelled = (action == MotionEvent.ACTION_CANCEL) || touchCancelled
            // Suppress firing if the user did a quick standalone 2-finger tap purely to swap bugs
            val standaloneSwapOnly = swappedThisGesture && !touchMovedPastSlop

            if (touchDirectPassthrough) {
                nativeSendMouseButton(BTN_LEFT, false, gx, gy)
            } else if (!cancelled && !standaloneSwapOnly) {
                rootFrame.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
                nativeTapMouseButton(BTN_LEFT, gx, gy)
            }

            aimOverlay.hide()
            activePointerId = MotionEvent.INVALID_POINTER_ID
            touchCancelled = false
            swappedThisGesture = false
            reticleVisible = false
            return true
        }

        return true
    }

    // ==================== External Mouse, Keyboard & Gamepad ====================

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        if (!gameStarted) return super.onGenericMotionEvent(event)
        val src = event.source
        if ((src and InputDevice.SOURCE_MOUSE) != 0 || (src and InputDevice.SOURCE_TOUCHPAD) != 0) {
            if (event.actionMasked == MotionEvent.ACTION_HOVER_MOVE) {
                val loc = IntArray(2)
                surfaceView.getLocationOnScreen(loc)
                val (gx, gy) = viewToGameCoords(event.rawX - loc[0], event.rawY - loc[1])
                lastGameX = gx
                lastGameY = gy
                nativeSendMouseMove(gx, gy, 0)
                return true
            }
            if (event.actionMasked == MotionEvent.ACTION_SCROLL) {
                if (abs(event.getAxisValue(MotionEvent.AXIS_VSCROLL)) > 0.1f) {
                    nativeTapMouseButton(BTN_RIGHT, -1, -1)
                    return true
                }
            }
        }
        if ((src and InputDevice.SOURCE_JOYSTICK) != 0 && event.actionMasked == MotionEvent.ACTION_MOVE) {
            val ax = event.getAxisValue(MotionEvent.AXIS_X)
            val ay = event.getAxisValue(MotionEvent.AXIS_Y)
            if (abs(ax) > 0.18f || abs(ay) > 0.18f) {
                lastGameX = (lastGameX + (ax * 22f).roundToInt()).coerceIn(0, GAME_W - 1)
                lastGameY = (lastGameY + (ay * 22f).roundToInt()).coerceIn(0, GAME_H - 1)
                nativeSendMouseMove(lastGameX, lastGameY, 0)
                return true
            }
        }
        return super.onGenericMotionEvent(event)
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (keyCode == KeyEvent.KEYCODE_BACK) {
            if (!inMenu && gameStarted) {
                // During live gameplay: toggle Tumblebugs's built-in pause
                sendKeyPulse(VK_P, 'p'.code)
                return true
            }
            showExitConfirmDialog()
            return true
        }
        if (!gameStarted) return super.onKeyDown(keyCode, event)

        when (keyCode) {
            KeyEvent.KEYCODE_BUTTON_A -> {
                nativeTapMouseButton(BTN_LEFT, lastGameX, lastGameY)
                return true
            }
            KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_R1 -> {
                nativeTapMouseButton(BTN_RIGHT, -1, -1)
                return true
            }
            KeyEvent.KEYCODE_BUTTON_Y, KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_SPACE -> {
                nativeSendKey(VK_SPACE, true, ' '.code)
                return true
            }
            KeyEvent.KEYCODE_BUTTON_START -> {
                sendKeyPulse(VK_P, 'p'.code)
                return true
            }
            KeyEvent.KEYCODE_DEL -> { nativeSendKey(VK_BACK, true, 8); return true }
            KeyEvent.KEYCODE_ENTER -> { nativeSendKey(VK_RETURN, true, 13); return true }
            KeyEvent.KEYCODE_ESCAPE -> { nativeSendKey(VK_ESCAPE, true, 27); return true }
        }

        val ch = event.unicodeChar
        if (ch in 32..126) {
            val vk = if (ch in 'a'.code..'z'.code) ch - 32 else ch
            nativeSendKey(vk, true, ch)
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (!gameStarted) return super.onKeyUp(keyCode, event)
        when (keyCode) {
            KeyEvent.KEYCODE_SPACE, KeyEvent.KEYCODE_BUTTON_Y, KeyEvent.KEYCODE_BUTTON_L1 -> {
                nativeSendKey(VK_SPACE, false, 0); return true
            }
            KeyEvent.KEYCODE_DEL -> { nativeSendKey(VK_BACK, false, 0); return true }
            KeyEvent.KEYCODE_ENTER -> { nativeSendKey(VK_RETURN, false, 0); return true }
            KeyEvent.KEYCODE_ESCAPE -> { nativeSendKey(VK_ESCAPE, false, 0); return true }
        }
        val ch = event.unicodeChar
        if (ch in 32..126) {
            val vk = if (ch in 'a'.code..'z'.code) ch - 32 else ch
            nativeSendKey(vk, false, 0)
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun showExitConfirmDialog() {
        if (exitDialog != null) return
        val dlg = AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Exit Tumblebugs?")
            .setPositiveButton("Exit") { _, _ ->
                if (gameStarted) {
                    nativeFlushSaves()
                    nativeRequestQuit()
                }
                finish()
            }
            .setNegativeButton("Cancel", null)
            .setOnDismissListener {
                exitDialog = null
                applyImmersiveMode()
            }
            .create()
        exitDialog = dlg
        dlg.show()
    }

    // ==================== SurfaceHolder.Callback & Lifecycle ====================

    override fun surfaceCreated(holder: SurfaceHolder) {
        if (!nativeLoaded) return
        val w = surfaceView.width.coerceAtLeast(1024)
        val h = surfaceView.height.coerceAtLeast(768)
        nativeSurfaceCreated(holder.surface, w, h)
        if (!gameStarted) {
            gameStarted = true
            nativeSetHideCursor(true)
            nativeSetAspectFill(true)
            nativeStartGame(assets, saveDir.absolutePath, w, h, true)
        }
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        if (!nativeLoaded) return
        nativeSurfaceChanged(width, height)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        if (!nativeLoaded) return
        nativeSurfaceDestroyed()
    }

    override fun onResume() {
        super.onResume()
        applyImmersiveMode()
        if (gameStarted) nativeSetPaused(false)
    }

    override fun onPause() {
        if (gameStarted) {
            nativeFlushSaves()
            nativeSetPaused(true)
        }
        super.onPause()
    }

    override fun onDestroy() {
        uiHandler.removeCallbacks(statePollRunnable)
        uiHandler.removeCallbacks(showReticleRunnable)
        if (gameStarted && isFinishing) {
            nativeFlushSaves()
            nativeRequestQuit()
        }
        super.onDestroy()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus && !textInputActive) applyImmersiveMode()
    }

    private fun applyImmersiveMode() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let { ctrl ->
                ctrl.hide(WindowInsets.Type.statusBars() or WindowInsets.Type.navigationBars())
                ctrl.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            @Suppress("DEPRECATION")
            window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    or View.SYSTEM_UI_FLAG_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    or View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                )
        }
    }
}
