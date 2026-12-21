package com.tumblebugs.android

import android.app.Activity
import android.app.AlertDialog
import android.content.Intent
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.text.InputType
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.view.WindowManager
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.ScrollView
import android.widget.SeekBar
import android.widget.TextView
import android.widget.Toast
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

        private const val REQ_EXPORT_SAVES = 4101
        private const val REQ_IMPORT_SAVES = 4102

        private const val COLOR_GARDEN_BG = 0xFF0B1810.toInt()
        private const val COLOR_SIDEBAR_BG = 0xFF102216.toInt()
        private const val COLOR_BTN_BG = 0xFF1B3A25.toInt()
        private const val COLOR_BTN_ACCENT = 0xFF8C2D19.toInt()
        private const val COLOR_BTN_GOLD = 0xFF3E4C1E.toInt()
        private const val COLOR_BORDER = 0xFF3C6E47.toInt()
        private const val COLOR_TEXT = 0xFFF5F1DC.toInt()
        private const val COLOR_TEXT_MUTED = 0xFFB8C9B8.toInt()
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
    private external fun nativeSendKey(vk: Int, down: Boolean, ch: Int)
    private external fun nativeFrameCount(): Long
    private external fun nativeIsInMenu(): Boolean
    private external fun nativeIsTextInputActive(): Boolean
    private external fun nativeFlushSaves()
    private external fun nativeRequestQuit()

    private lateinit var prefs: GamePrefs
    private lateinit var saveManager: SaveManager

    private lateinit var rootFrame: FrameLayout
    private lateinit var splitContainer: LinearLayout
    private lateinit var leftSidebar: LinearLayout
    private lateinit var rightSidebar: LinearLayout
    private lateinit var gameContainer: FrameLayout
    private lateinit var surfaceView: SurfaceView
    private lateinit var aimOverlay: AimOverlayView
    private lateinit var floatingOverlay: FrameLayout

    private var abcSidebarBtn: Button? = null
    private var abcFloatingBtn: Button? = null
    private var fireSidebarBtn: Button? = null
    private var fireFloatingBtn: Button? = null

    private val uiHandler = Handler(Looper.getMainLooper())
    private var gameStarted = false
    private var settingsDialog: AlertDialog? = null
    private var textInputDialog: AlertDialog? = null
    private var lastTextInputActive = false
    private var lastInMenu = true

    // Touch gesture state
    private var activePointerId = MotionEvent.INVALID_POINTER_ID
    private var touchDownTimeMs = 0L
    private var touchDownViewX = 0f
    private var touchDownViewY = 0f
    private var touchMovedPastSlop = false
    private var touchDirectPassthrough = false
    private var touchCancelled = false
    private var lastGameX = GAME_W / 2
    private var lastGameY = GAME_H / 2

    private val density: Float get() = resources.displayMetrics.density
    private fun dp(v: Int): Int = (v * density).roundToInt()

    private val uiPollRunnable = object : Runnable {
        override fun run() {
            if (gameStarted && settingsDialog == null) {
                val inMenu = runCatching { nativeIsInMenu() }.getOrDefault(false)
                val textActive = runCatching { nativeIsTextInputActive() }.getOrDefault(false)
                if (inMenu != lastInMenu) {
                    lastInMenu = inMenu
                    updateDynamicButtons()
                }
                if (textActive && !lastTextInputActive && textInputDialog == null) {
                    showTextInputDialog()
                }
                lastTextInputActive = textActive
            }
            uiHandler.postDelayed(this, 250L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        prefs = GamePrefs(this)
        saveManager = SaveManager(this)

        if (!nativeLoaded) {
            AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Tumblebugs Native Library Error")
                .setMessage("Failed to load libtumblebugs.so:\n${nativeLoadError ?: "unknown error"}")
                .setCancelable(false)
                .setPositiveButton("Close") { _, _ -> finish() }
                .show()
            return
        }

        buildLayout()
        setContentView(rootFrame)
        applyImmersiveMode()
        applyLayoutMode()

        uiHandler.postDelayed(uiPollRunnable, 500L)
    }

    private fun buildLayout() {
        rootFrame = FrameLayout(this).apply {
            setBackgroundColor(COLOR_GARDEN_BG)
        }

        splitContainer = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            setBackgroundColor(COLOR_GARDEN_BG)
        }

        leftSidebar = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            setBackgroundColor(COLOR_SIDEBAR_BG)
            setPadding(dp(6), dp(10), dp(6), dp(10))
        }

        rightSidebar = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            setBackgroundColor(COLOR_SIDEBAR_BG)
            setPadding(dp(6), dp(10), dp(6), dp(10))
        }

        gameContainer = FrameLayout(this).apply {
            setBackgroundColor(Color.BLACK)
        }

        surfaceView = SurfaceView(this).apply {
            holder.addCallback(this@GameActivity)
            isFocusable = true
            isFocusableInTouchMode = true
            setOnTouchListener { _, ev -> handlePlayfieldTouch(ev) }
        }

        aimOverlay = AimOverlayView(this)

        gameContainer.addView(
            surfaceView,
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        )
        gameContainer.addView(
            aimOverlay,
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        )

        splitContainer.addView(leftSidebar)
        splitContainer.addView(gameContainer)
        splitContainer.addView(rightSidebar)

        floatingOverlay = FrameLayout(this).apply {
            isClickable = false
            isFocusable = false
        }

        rootFrame.addView(
            splitContainer,
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        )
        rootFrame.addView(
            floatingOverlay,
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT)
        )

        rootFrame.addOnLayoutChangeListener { _, l, t, r, b, ol, ot, or, ob ->
            if ((r - l) != (or - ol) || (b - t) != (ob - ot)) {
                updatePlayfieldSizing()
            }
        }
    }

    private fun makeActionButton(
        label: String,
        subLabel: String? = null,
        bgColor: Int = COLOR_BTN_BG,
        compact: Boolean = false,
        onTap: () -> Unit
    ): Button {
        val text = if (subLabel != null) "$label\n$subLabel" else label
        return Button(this).apply {
            this.text = text
            isAllCaps = false
            setTextColor(COLOR_TEXT)
            textSize = if (compact) 11f else 12.5f
            typeface = Typeface.DEFAULT_BOLD
            setPadding(dp(4), dp(4), dp(4), dp(4))
            minWidth = 0
            minimumWidth = 0
            minHeight = 0
            minimumHeight = 0
            gravity = Gravity.CENTER
            background = GradientDrawable().apply {
                cornerRadius = dp(12).toFloat()
                setColor(bgColor)
                setStroke(dp(1), COLOR_BORDER)
            }
            setOnClickListener {
                performLightHaptic()
                onTap()
            }
        }
    }

    private fun rebuildControls() {
        leftSidebar.removeAllViews()
        rightSidebar.removeAllViews()
        floatingOverlay.removeAllViews()
        abcSidebarBtn = null
        abcFloatingBtn = null
        fireSidebarBtn = null
        fireFloatingBtn = null

        val primarySide = if (prefs.handedness == Handedness.RIGHT_HANDED) leftSidebar else rightSidebar
        val utilitySide = if (prefs.handedness == Handedness.RIGHT_HANDED) rightSidebar else leftSidebar

        // Sidebar buttons (visible in 4:3 Crisp + Sidebars mode)
        val swapBtn = makeActionButton("SWAP", "Bug", COLOR_BTN_ACCENT) { triggerSwapBug() }
        val padBtn = makeActionButton("PAD", "Jump", COLOR_BTN_GOLD) { triggerPadSwitch() }
        val fireBtn = makeActionButton("FIRE", "Shoot", 0xFFA6341B.toInt()) { triggerFireAtCurrentAim() }
        fireSidebarBtn = fireBtn

        val gearBtn = makeActionButton("⚙", "Menu", COLOR_BTN_BG) { showQuickSettingsDialog() }
        val pauseBtn = makeActionButton("II", "Pause", COLOR_BTN_BG) { triggerPauseKey() }
        val abcBtn = makeActionButton("ABC", "Text", COLOR_BTN_BG) { showTextInputDialog() }
        abcSidebarBtn = abcBtn

        fun addSidebarBtn(parent: LinearLayout, b: Button, heightDp: Int, topMarginDp: Int = 8) {
            val lp = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(heightDp)).apply {
                topMargin = dp(topMarginDp)
            }
            parent.addView(b, lp)
        }

        // Primary thumb column: spacer pushes SWAP/PAD to natural thumb zone
        primarySide.addView(View(this), LinearLayout.LayoutParams(1, 0, 1f))
        addSidebarBtn(primarySide, fireBtn, 68, 0)
        addSidebarBtn(primarySide, padBtn, 56, 8)
        addSidebarBtn(primarySide, swapBtn, 72, 10)

        // Utility column: Settings & Pause at top, ABC near bottom
        addSidebarBtn(utilitySide, gearBtn, 52, 2)
        addSidebarBtn(utilitySide, pauseBtn, 52, 8)
        utilitySide.addView(View(this), LinearLayout.LayoutParams(1, 0, 1f))
        addSidebarBtn(utilitySide, abcBtn, 52, 8)

        // Floating corner controls (visible in Fullscreen Fill mode)
        val alphaVal = prefs.hudOpacity / 100f
        val isRight = prefs.handedness == Handedness.RIGHT_HANDED
        val primaryGravity = if (isRight) Gravity.BOTTOM or Gravity.START else Gravity.BOTTOM or Gravity.END
        val utilTopGravity = if (isRight) Gravity.TOP or Gravity.END else Gravity.TOP or Gravity.START
        val utilBotGravity = if (isRight) Gravity.BOTTOM or Gravity.END else Gravity.BOTTOM or Gravity.START

        val floatPrimary = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            alpha = alphaVal
        }
        val fFire = makeActionButton("FIRE", null, 0xFFA6341B.toInt(), compact = true) { triggerFireAtCurrentAim() }
        fireFloatingBtn = fFire
        val fPad = makeActionButton("PAD", null, COLOR_BTN_GOLD, compact = true) { triggerPadSwitch() }
        val fSwap = makeActionButton("SWAP", null, COLOR_BTN_ACCENT, compact = true) { triggerSwapBug() }
        floatPrimary.addView(fFire, LinearLayout.LayoutParams(dp(64), dp(48)).apply { bottomMargin = dp(8) })
        floatPrimary.addView(fPad, LinearLayout.LayoutParams(dp(64), dp(44)).apply { bottomMargin = dp(8) })
        floatPrimary.addView(fSwap, LinearLayout.LayoutParams(dp(68), dp(54)))

        floatingOverlay.addView(
            floatPrimary,
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, primaryGravity).apply {
                setMargins(dp(12), dp(12), dp(12), dp(12))
            }
        )

        val floatTop = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            alpha = alphaVal
        }
        val fPause = makeActionButton("II", null, COLOR_BTN_BG, compact = true) { triggerPauseKey() }
        val fGear = makeActionButton("⚙", null, COLOR_BTN_BG, compact = true) { showQuickSettingsDialog() }
        floatTop.addView(fPause, LinearLayout.LayoutParams(dp(44), dp(40)).apply { marginEnd = dp(6) })
        floatTop.addView(fGear, LinearLayout.LayoutParams(dp(44), dp(40)))
        floatingOverlay.addView(
            floatTop,
            FrameLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, utilTopGravity).apply {
                setMargins(dp(12), dp(10), dp(12), dp(10))
            }
        )

        val fAbc = makeActionButton("ABC", null, COLOR_BTN_BG, compact = true) { showTextInputDialog() }.apply {
            alpha = alphaVal
        }
        abcFloatingBtn = fAbc
        floatingOverlay.addView(
            fAbc,
            FrameLayout.LayoutParams(dp(56), dp(42), utilBotGravity).apply {
                setMargins(dp(12), dp(12), dp(12), dp(12))
            }
        )

        updateDynamicButtons()
    }

    private fun updateDynamicButtons() {
        val showFire = prefs.aimMode == AimMode.AIM_PLUS_FIRE
        val showAbc = lastInMenu || lastTextInputActive
        fireSidebarBtn?.visibility = if (showFire) View.VISIBLE else View.GONE
        fireFloatingBtn?.visibility = if (showFire) View.VISIBLE else View.GONE
        abcSidebarBtn?.visibility = if (showAbc) View.VISIBLE else View.GONE
        abcFloatingBtn?.visibility = if (showAbc) View.VISIBLE else View.GONE
    }

    private fun applyLayoutMode() {
        rebuildControls()
        val isFill = prefs.aspectMode == AspectMode.FULLSCREEN_FILL
        leftSidebar.visibility = if (isFill) View.GONE else View.VISIBLE
        rightSidebar.visibility = if (isFill) View.GONE else View.VISIBLE
        floatingOverlay.visibility = if (isFill) View.VISIBLE else View.GONE
        updatePlayfieldSizing()
        if (gameStarted) {
            nativeSetAspectFill(isFill)
            nativeSetHideCursor(true)
        }
    }

    private fun updatePlayfieldSizing() {
        val totalW = rootFrame.width
        val totalH = rootFrame.height
        if (totalW <= 0 || totalH <= 0) return

        val isFill = prefs.aspectMode == AspectMode.FULLSCREEN_FILL
        if (isFill) {
            gameContainer.layoutParams = LinearLayout.LayoutParams(totalW, totalH)
            return
        }

        // Compute largest crisp 4:3 rect that still leaves room for sidebars on widescreen phones
        val minSidebar = dp(64)
        var targetH = totalH
        var targetW = (targetH * 4) / 3
        if (targetW > totalW) {
            targetW = totalW
            targetH = (targetW * 3) / 4
        }
        val leftover = totalW - targetW
        if (leftover >= minSidebar * 2) {
            val sideW = (leftover / 2).coerceAtMost(dp(96))
            leftSidebar.visibility = View.VISIBLE
            rightSidebar.visibility = View.VISIBLE
            floatingOverlay.visibility = View.GONE
            leftSidebar.layoutParams = LinearLayout.LayoutParams(sideW, totalH)
            rightSidebar.layoutParams = LinearLayout.LayoutParams(sideW, totalH)
            gameContainer.layoutParams = LinearLayout.LayoutParams(targetW, targetH)
        } else {
            // Narrow/tablet 4:3 screen: no room for sidebars, fall back to compact floating controls
            leftSidebar.visibility = View.GONE
            rightSidebar.visibility = View.GONE
            floatingOverlay.visibility = View.VISIBLE
            gameContainer.layoutParams = LinearLayout.LayoutParams(targetW, targetH)
        }
    }

    // ==================== Touch & Input Translation ====================

    private fun viewToGameCoords(vx: Float, vy: Float, applyVerticalOffset: Boolean): Pair<Int, Int> {
        val w = surfaceView.width.coerceAtLeast(1).toFloat()
        val h = surfaceView.height.coerceAtLeast(1).toFloat()
        val yAdj = if (applyVerticalOffset) vy - prefs.fingerOffset.offsetDp * density else vy
        val gx = ((vx / w) * GAME_W).roundToInt().coerceIn(0, GAME_W - 1)
        val gy = ((yAdj / h) * GAME_H).roundToInt().coerceIn(0, GAME_H - 1)
        return gx to gy
    }

    private fun handlePlayfieldTouch(ev: MotionEvent): Boolean {
        if (!gameStarted) return true

        val action = ev.actionMasked
        val idx = ev.actionIndex
        val pid = ev.getPointerId(idx)

        // Two-finger instant bug swap (RMB) without disturbing primary aim!
        if (action == MotionEvent.ACTION_POINTER_DOWN) {
            if (prefs.twoFingerSwap && !lastInMenu && activePointerId != MotionEvent.INVALID_POINTER_ID) {
                performMediumHaptic()
                triggerSwapBug()
            }
            return true
        }

        if (action == MotionEvent.ACTION_DOWN) {
            activePointerId = pid
            touchDownTimeMs = ev.eventTime
            touchDownViewX = ev.getX(idx)
            touchDownViewY = ev.getY(idx)
            touchMovedPastSlop = false
            touchCancelled = false

            val (rawGx, rawGy) = viewToGameCoords(touchDownViewX, touchDownViewY, false)
            lastGameX = rawGx
            lastGameY = rawGy

            // Menus, top 62px HUD strip (Menu/Help/Options), or Instant Tap use direct click-through
            val isTopHudStrip = rawGy < 62
            touchDirectPassthrough = lastInMenu || isTopHudStrip || prefs.aimMode == AimMode.INSTANT_TAP

            if (touchDirectPassthrough) {
                nativeSendMouseMove(rawGx, rawGy, 1)
                nativeSendMouseButton(BTN_LEFT, true, rawGx, rawGy)
                aimOverlay.hide()
            } else {
                // Smart Aim & Release OR Aim + Dedicated FIRE: aim immediately on down
                nativeSendMouseMove(rawGx, rawGy, 0)
                if (prefs.showAimGuide) {
                    aimOverlay.updateAim(touchDownViewX, touchDownViewY, isCancelled = false)
                }
            }
            return true
        }

        if (action == MotionEvent.ACTION_MOVE) {
            val pIdx = ev.findPointerIndex(activePointerId)
            if (pIdx < 0) return true

            val slopPx = 12f * density
            val curX = ev.getX(pIdx)
            val curY = ev.getY(pIdx)
            if (!touchMovedPastSlop && hypot((curX - touchDownViewX).toDouble(), (curY - touchDownViewY).toDouble()) > slopPx) {
                touchMovedPastSlop = true
            }

            // Replay high-rate historical points (120-240 Hz displays)
            val useOffset = !touchDirectPassthrough && touchMovedPastSlop
            for (h in 0 until ev.historySize) {
                val hx = ev.getHistoricalX(pIdx, h)
                val hy = ev.getHistoricalY(pIdx, h)
                val (gx, gy) = viewToGameCoords(hx, hy, useOffset)
                nativeSendMouseMove(gx, gy, if (touchDirectPassthrough) 1 else 0)
            }

            val (gx, gy) = viewToGameCoords(curX, curY, useOffset)
            lastGameX = gx
            lastGameY = gy
            nativeSendMouseMove(gx, gy, if (touchDirectPassthrough) 1 else 0)

            if (!touchDirectPassthrough) {
                // Dragging into top 52px cancel strip cancels a held shot in Smart Aim mode
                val canCancel = prefs.aimMode == AimMode.SMART_AIM_RELEASE && touchMovedPastSlop
                val rawGy = viewToGameCoords(curX, curY, false).second
                touchCancelled = canCancel && rawGy < 52
                if (prefs.showAimGuide) {
                    val reticleY = if (useOffset) (curY - prefs.fingerOffset.offsetDp * density).coerceAtLeast(8f) else curY
                    aimOverlay.updateAim(curX, reticleY, isCancelled = touchCancelled)
                }
            }
            return true
        }

        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_POINTER_UP || action == MotionEvent.ACTION_CANCEL) {
            if (action == MotionEvent.ACTION_POINTER_UP && pid != activePointerId) {
                return true
            }
            val pIdx = ev.findPointerIndex(activePointerId)
            val upX = if (pIdx >= 0) ev.getX(pIdx) else touchDownViewX
            val upY = if (pIdx >= 0) ev.getY(pIdx) else touchDownViewY
            val cancelled = (action == MotionEvent.ACTION_CANCEL) || touchCancelled

            if (touchDirectPassthrough) {
                val (gx, gy) = viewToGameCoords(upX, upY, false)
                lastGameX = gx
                lastGameY = gy
                nativeSendMouseButton(BTN_LEFT, false, gx, gy)
            } else if (!cancelled && prefs.aimMode == AimMode.SMART_AIM_RELEASE) {
                val heldMs = ev.eventTime - touchDownTimeMs
                val quickTap = !touchMovedPastSlop && heldMs < 180L
                val (gx, gy) = viewToGameCoords(upX, upY, !quickTap)
                lastGameX = gx
                lastGameY = gy
                performLightHaptic()
                fireClickAt(gx, gy)
            }

            aimOverlay.hide()
            activePointerId = MotionEvent.INVALID_POINTER_ID
            touchCancelled = false
            return true
        }

        return true
    }

    private fun fireClickAt(gx: Int, gy: Int) {
        nativeSendMouseMove(gx, gy, 0)
        nativeSendMouseButton(BTN_LEFT, true, gx, gy)
        uiHandler.postDelayed({
            nativeSendMouseButton(BTN_LEFT, false, gx, gy)
        }, 40L)
    }

    private fun triggerFireAtCurrentAim() {
        fireClickAt(lastGameX, lastGameY)
    }

    private fun triggerSwapBug() {
        nativeSendMouseButton(BTN_RIGHT, true, lastGameX, lastGameY)
        uiHandler.postDelayed({
            nativeSendMouseButton(BTN_RIGHT, false, lastGameX, lastGameY)
        }, 40L)
    }

    private fun triggerPadSwitch() {
        nativeSendKey(VK_SPACE, true, ' '.code)
        uiHandler.postDelayed({
            nativeSendKey(VK_SPACE, false, 0)
        }, 45L)
    }

    private fun triggerPauseKey() {
        nativeSendKey(VK_P, true, 'p'.code)
        uiHandler.postDelayed({
            nativeSendKey(VK_P, false, 0)
        }, 45L)
    }

    private fun performLightHaptic() {
        if (!prefs.hapticsEnabled) return
        rootFrame.performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP)
    }

    private fun performMediumHaptic() {
        if (!prefs.hapticsEnabled) return
        rootFrame.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
    }

    // ==================== External Mouse, Keyboard & Gamepad ====================

    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        if (!gameStarted) return super.onGenericMotionEvent(event)
        val src = event.source
        if ((src and InputDevice.SOURCE_MOUSE) != 0 || (src and InputDevice.SOURCE_TOUCHPAD) != 0) {
            if (event.actionMasked == MotionEvent.ACTION_HOVER_MOVE) {
                val loc = IntArray(2)
                surfaceView.getLocationOnScreen(loc)
                val lx = event.rawX - loc[0]
                val ly = event.rawY - loc[1]
                val (gx, gy) = viewToGameCoords(lx, ly, false)
                lastGameX = gx
                lastGameY = gy
                nativeSendMouseMove(gx, gy, 0)
                return true
            }
            if (event.actionMasked == MotionEvent.ACTION_SCROLL) {
                if (abs(event.getAxisValue(MotionEvent.AXIS_VSCROLL)) > 0.1f) {
                    triggerSwapBug()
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
            if (settingsDialog != null) {
                settingsDialog?.dismiss()
            } else {
                showQuickSettingsDialog()
            }
            return true
        }
        if (!gameStarted) return super.onKeyDown(keyCode, event)

        when (keyCode) {
            KeyEvent.KEYCODE_BUTTON_A -> { triggerFireAtCurrentAim(); return true }
            KeyEvent.KEYCODE_BUTTON_B, KeyEvent.KEYCODE_BUTTON_X, KeyEvent.KEYCODE_BUTTON_R1 -> {
                triggerSwapBug(); return true
            }
            KeyEvent.KEYCODE_BUTTON_Y, KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_SPACE -> {
                nativeSendKey(VK_SPACE, true, ' '.code); return true
            }
            KeyEvent.KEYCODE_BUTTON_START -> { triggerPauseKey(); return true }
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

    // ==================== Native Text Input Dialog ====================

    private fun showTextInputDialog() {
        if (textInputDialog != null) return
        val input = EditText(this).apply {
            hint = "Enter player name..."
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_CAP_WORDS
            setSingleLine(true)
            setTextColor(Color.WHITE)
            setHintTextColor(COLOR_TEXT_MUTED)
        }
        val container = FrameLayout(this).apply {
            setPadding(dp(20), dp(12), dp(20), dp(4))
            addView(input)
        }
        val dlg = AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Keyboard Input")
            .setMessage("Type text to send to Tumblebugs (e.g. player profile name).")
            .setView(container)
            .setPositiveButton("Send") { _, _ ->
                val text = input.text?.toString() ?: ""
                sendStringToGame(text, sendEnter = true)
            }
            .setNeutralButton("Backspace") { _, _ ->
                nativeSendKey(VK_BACK, true, 8)
                uiHandler.postDelayed({ nativeSendKey(VK_BACK, false, 0) }, 30L)
            }
            .setNegativeButton("Cancel", null)
            .setOnDismissListener {
                textInputDialog = null
                applyImmersiveMode()
            }
            .create()
        textInputDialog = dlg
        dlg.window?.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_STATE_VISIBLE)
        dlg.show()
        input.requestFocus()
    }

    private fun sendStringToGame(text: String, sendEnter: Boolean) {
        var delay = 0L
        for (c in text) {
            val code = c.code
            if (code in 32..126) {
                val vk = if (code in 'a'.code..'z'.code) code - 32 else code
                uiHandler.postDelayed({ nativeSendKey(vk, true, code) }, delay)
                uiHandler.postDelayed({ nativeSendKey(vk, false, 0) }, delay + 25L)
                delay += 45L
            }
        }
        if (sendEnter) {
            uiHandler.postDelayed({ nativeSendKey(VK_RETURN, true, 13) }, delay)
            uiHandler.postDelayed({ nativeSendKey(VK_RETURN, false, 0) }, delay + 30L)
        }
    }

    // ==================== In-Game Quick Settings & Save Manager Drawer ====================

    private fun showQuickSettingsDialog() {
        if (settingsDialog != null) return
        if (gameStarted) {
            nativeSetPaused(true)
            nativeFlushSaves()
        }

        val scroll = ScrollView(this)
        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(18), dp(14), dp(18), dp(14))
            setBackgroundColor(COLOR_SIDEBAR_BG)
        }
        scroll.addView(col)

        fun addHeader(title: String) {
            col.addView(TextView(this).apply {
                text = title
                setTextColor(0xFFFFD86B.toInt())
                textSize = 14f
                typeface = Typeface.DEFAULT_BOLD
                setPadding(0, dp(12), 0, dp(4))
            })
        }

        // 1. Touch Aim Mode
        addHeader("Touch Controls")
        val aimGroup = RadioGroup(this)
        AimMode.values().forEachIndexed { idx, mode ->
            val rb = RadioButton(this).apply {
                id = 1000 + idx
                text = "${mode.label}\n  ${mode.desc}"
                setTextColor(COLOR_TEXT)
                textSize = 12.5f
                isChecked = (prefs.aimMode == mode)
                setOnClickListener {
                    prefs.aimMode = mode
                    updateDynamicButtons()
                }
            }
            aimGroup.addView(rb)
        }
        col.addView(aimGroup)

        // Finger Offset
        addHeader("Finger Offset (Smart Aim)")
        val offGroup = RadioGroup(this).apply { orientation = LinearLayout.HORIZONTAL }
        FingerOffset.values().forEachIndexed { idx, fo ->
            val rb = RadioButton(this).apply {
                id = 1100 + idx
                text = fo.label
                setTextColor(COLOR_TEXT)
                textSize = 12f
                isChecked = (prefs.fingerOffset == fo)
                setPadding(0, 0, dp(10), 0)
                setOnClickListener { prefs.fingerOffset = fo }
            }
            offGroup.addView(rb)
        }
        col.addView(offGroup)

        col.addView(CheckBox(this).apply {
            text = "Show live aim reticle guide"
            setTextColor(COLOR_TEXT)
            isChecked = prefs.showAimGuide
            setOnCheckedChangeListener { _, checked -> prefs.showAimGuide = checked }
        })
        col.addView(CheckBox(this).apply {
            text = "Two-finger tap to swap bug (RMB)"
            setTextColor(COLOR_TEXT)
            isChecked = prefs.twoFingerSwap
            setOnCheckedChangeListener { _, checked -> prefs.twoFingerSwap = checked }
        })
        col.addView(CheckBox(this).apply {
            text = "Haptic feedback on fire & swap"
            setTextColor(COLOR_TEXT)
            isChecked = prefs.hapticsEnabled
            setOnCheckedChangeListener { _, checked -> prefs.hapticsEnabled = checked }
        })

        // 2. Display & Layout
        addHeader("Display & Ergonomics")
        val aspectGroup = RadioGroup(this)
        AspectMode.values().forEachIndexed { idx, am ->
            val rb = RadioButton(this).apply {
                id = 1200 + idx
                text = am.label
                setTextColor(COLOR_TEXT)
                isChecked = (prefs.aspectMode == am)
                setOnClickListener {
                    prefs.aspectMode = am
                    applyLayoutMode()
                }
            }
            aspectGroup.addView(rb)
        }
        col.addView(aspectGroup)

        val handGroup = RadioGroup(this).apply { orientation = LinearLayout.HORIZONTAL }
        Handedness.values().forEachIndexed { idx, h ->
            val rb = RadioButton(this).apply {
                id = 1300 + idx
                text = h.label
                setTextColor(COLOR_TEXT)
                isChecked = (prefs.handedness == h)
                setPadding(0, 0, dp(14), 0)
                setOnClickListener {
                    prefs.handedness = h
                    applyLayoutMode()
                }
            }
            handGroup.addView(rb)
        }
        col.addView(handGroup)

        val opacityLabel = TextView(this).apply {
            text = "Fullscreen HUD Opacity: ${prefs.hudOpacity}%"
            setTextColor(COLOR_TEXT_MUTED)
            textSize = 12f
            setPadding(0, dp(6), 0, dp(2))
        }
        col.addView(opacityLabel)
        col.addView(SeekBar(this).apply {
            max = 75
            progress = (prefs.hudOpacity - 25).coerceIn(0, 75)
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, p: Int, fromUser: Boolean) {
                    val v = p + 25
                    prefs.hudOpacity = v
                    opacityLabel.text = "Fullscreen HUD Opacity: $v%"
                    applyLayoutMode()
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
            })
        })

        // 3. Saves & Diagnostics
        addHeader("Saves & Diagnostics")
        val summary = saveManager.summarize()
        val frames = if (gameStarted) runCatching { nativeFrameCount() }.getOrDefault(0L) else 0L
        col.addView(TextView(this).apply {
            text = "Save files: ${summary.fileCount} (${summary.totalBytes} B) • Frames: $frames"
            setTextColor(COLOR_TEXT_MUTED)
            textSize = 12f
            setPadding(0, 0, 0, dp(8))
        })

        val saveRow1 = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
        val exportBtn = makeActionButton("Export .zip", null, COLOR_BTN_BG, compact = true) {
            val intent = Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "application/zip"
                putExtra(Intent.EXTRA_TITLE, "tumblebugs-saves.zip")
            }
            startActivityForResult(intent, REQ_EXPORT_SAVES)
        }
        val importBtn = makeActionButton("Import .zip", null, COLOR_BTN_BG, compact = true) {
            val intent = Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "application/zip"
            }
            startActivityForResult(intent, REQ_IMPORT_SAVES)
        }
        saveRow1.addView(exportBtn, LinearLayout.LayoutParams(0, dp(42), 1f).apply { marginEnd = dp(6) })
        saveRow1.addView(importBtn, LinearLayout.LayoutParams(0, dp(42), 1f))
        col.addView(saveRow1)

        val saveRow2 = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, dp(8), 0, 0)
        }
        val logBtn = makeActionButton("View boot.log", null, COLOR_BTN_BG, compact = true) { showBootLogDialog() }
        val resetBtn = makeActionButton("Reset Saves", null, COLOR_BTN_ACCENT, compact = true) {
            AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Reset Tumblebugs Saves?")
                .setMessage("This deletes all player profiles, high scores, and config XMLs. Restart required after reset.")
                .setPositiveButton("Reset") { _, _ ->
                    val n = saveManager.resetSaves()
                    Toast.makeText(this, "Deleted $n save file(s)", Toast.LENGTH_SHORT).show()
                }
                .setNegativeButton("Cancel", null)
                .show()
        }
        saveRow2.addView(logBtn, LinearLayout.LayoutParams(0, dp(42), 1f).apply { marginEnd = dp(6) })
        saveRow2.addView(resetBtn, LinearLayout.LayoutParams(0, dp(42), 1f))
        col.addView(saveRow2)

        val dlg = AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("Tumblebugs Settings")
            .setView(scroll)
            .setPositiveButton("Resume") { d, _ -> d.dismiss() }
            .setNegativeButton("Exit Game") { _, _ ->
                if (gameStarted) {
                    nativeFlushSaves()
                    nativeRequestQuit()
                }
                finish()
            }
            .setOnDismissListener {
                settingsDialog = null
                if (gameStarted) nativeSetPaused(false)
                applyImmersiveMode()
            }
            .create()
        settingsDialog = dlg
        dlg.show()
    }

    private fun showBootLogDialog() {
        val tv = TextView(this).apply {
            text = saveManager.readBootLogTail()
            setTextColor(COLOR_TEXT)
            textSize = 10.5f
            typeface = Typeface.MONOSPACE
            setPadding(dp(14), dp(10), dp(14), dp(10))
            setTextIsSelectable(true)
        }
        val sv = ScrollView(this).apply { addView(tv) }
        AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
            .setTitle("boot.log")
            .setView(sv)
            .setPositiveButton("Close", null)
            .show()
    }

    @Deprecated("Deprecated in Java")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data ?: return
        if (resultCode != RESULT_OK) return
        when (requestCode) {
            REQ_EXPORT_SAVES -> {
                saveManager.exportToZip(uri)
                    .onSuccess { Toast.makeText(this, "Exported $it save file(s)", Toast.LENGTH_SHORT).show() }
                    .onFailure { Toast.makeText(this, "Export failed: ${it.message}", Toast.LENGTH_LONG).show() }
            }
            REQ_IMPORT_SAVES -> {
                saveManager.importFromZip(uri)
                    .onSuccess { Toast.makeText(this, "Imported $it file(s) — restart to load", Toast.LENGTH_LONG).show() }
                    .onFailure { Toast.makeText(this, "Import failed: ${it.message}", Toast.LENGTH_LONG).show() }
            }
        }
    }

    // ==================== SurfaceHolder.Callback & Lifecycle ====================

    override fun surfaceCreated(holder: SurfaceHolder) {
        if (!nativeLoaded) return
        val w = surfaceView.width.coerceAtLeast(1024)
        val h = surfaceView.height.coerceAtLeast(768)
        nativeSurfaceCreated(holder.surface, w, h)
        if (!gameStarted) {
            gameStarted = true
            val isFill = prefs.aspectMode == AspectMode.FULLSCREEN_FILL
            nativeSetHideCursor(true)
            nativeStartGame(assets, saveManager.saveDir.absolutePath, w, h, isFill)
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
        if (gameStarted && settingsDialog == null) {
            nativeSetPaused(false)
        }
    }

    override fun onPause() {
        if (gameStarted) {
            nativeFlushSaves()
            nativeSetPaused(true)
        }
        super.onPause()
    }

    override fun onDestroy() {
        uiHandler.removeCallbacks(uiPollRunnable)
        if (gameStarted && isFinishing) {
            nativeFlushSaves()
            nativeRequestQuit()
        }
        super.onDestroy()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) applyImmersiveMode()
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
