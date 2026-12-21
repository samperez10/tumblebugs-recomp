package com.tumblebugs.android

import android.content.Context
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.DashPathEffect
import android.graphics.Paint
import android.util.AttributeSet
import android.view.View
import kotlin.math.hypot

/**
 * Lightweight translucent aim-reticle overlay drawn over the playfield during
 * Smart Aim & Release or Aim + FIRE touch dragging.
 * Shows a crisp amber/gold target ring when active, or muted crimson with an X
 * when dragged into the cancel zone.
 */
class AimOverlayView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null
) : View(context, attrs) {

    private var active = false
    private var cancelled = false
    private var aimX = 0f
    private var aimY = 0f
    private var originX = 0f
    private var originY = 0f
    private var hasOrigin = false

    private val density = resources.displayMetrics.density

    private val ringPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.2f * density
        color = Color.argb(215, 255, 224, 112)
    }

    private val shadowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 4.2f * density
        color = Color.argb(120, 12, 24, 12)
    }

    private val dotPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.FILL
        color = Color.argb(235, 255, 244, 184)
    }

    private val linePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 1.6f * density
        color = Color.argb(115, 255, 232, 148)
        pathEffect = DashPathEffect(floatArrayOf(8f * density, 7f * density), 0f)
    }

    private val cancelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeWidth = 2.6f * density
        color = Color.argb(225, 240, 88, 76)
    }

    init {
        isClickable = false
        isFocusable = false
    }

    fun updateAim(x: Float, y: Float, isCancelled: Boolean, showOriginLine: Boolean = false, ox: Float = 0f, oy: Float = 0f) {
        active = true
        aimX = x
        aimY = y
        cancelled = isCancelled
        hasOrigin = showOriginLine
        originX = ox
        originY = oy
        invalidate()
    }

    fun hide() {
        if (!active) return
        active = false
        cancelled = false
        invalidate()
    }

    override fun onDraw(canvas: Canvas) {
        super.onDraw(canvas)
        if (!active) return

        val r = 18f * density
        val tick = 7f * density

        if (cancelled) {
            canvas.drawCircle(aimX, aimY, r, shadowPaint)
            canvas.drawCircle(aimX, aimY, r, cancelPaint)
            val xOff = 8f * density
            canvas.drawLine(aimX - xOff, aimY - xOff, aimX + xOff, aimY + xOff, cancelPaint)
            canvas.drawLine(aimX + xOff, aimY - xOff, aimX - xOff, aimY + xOff, cancelPaint)
            return
        }

        if (hasOrigin && hypot((aimX - originX).toDouble(), (aimY - originY).toDouble()) > 36.0 * density) {
            canvas.drawLine(originX, originY, aimX, aimY, linePaint)
        }

        canvas.drawCircle(aimX, aimY, r, shadowPaint)
        canvas.drawCircle(aimX, aimY, r, ringPaint)

        // Four subtle outer crosshair ticks
        canvas.drawLine(aimX - r - tick, aimY, aimX - r + 2f * density, aimY, ringPaint)
        canvas.drawLine(aimX + r - 2f * density, aimY, aimX + r + tick, aimY, ringPaint)
        canvas.drawLine(aimX, aimY - r - tick, aimX, aimY - r + 2f * density, ringPaint)
        canvas.drawLine(aimX, aimY + r - 2f * density, aimX, aimY + r + tick, ringPaint)

        // Center dot
        canvas.drawCircle(aimX, aimY, 3f * density, dotPaint)
    }
}
