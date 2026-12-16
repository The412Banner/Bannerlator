package com.K1rAQu.Machlator

import android.graphics.Canvas
import android.graphics.ColorFilter
import android.graphics.Paint
import android.graphics.Path
import android.graphics.PixelFormat
import android.graphics.RectF
import android.graphics.drawable.Drawable

/**
 * The launcher's icons, drawn in code as 2 px-weight line icons on a 24-unit grid (the APK carries no icon font and
 * no vector resources; symbol characters differ from phone to phone). One style for all: round caps and joins, no
 * fills except small dots.
 */
enum class Icon {
    GAMES, COMPONENTS, SETTINGS, PLAY, DISPLAY, CHIP, BUG, LOG, PLUS, BACK, FOLDER, TRASH, INFO, CHECK, DOWNLOAD, LIST, STORE, REFRESH, LOGOUT, PAUSE,
    NETWORK, GAMEPAD, GAUGE, CLOSE
}

class IconDrawable(private val icon: Icon, color: Int, private val sizePx: Int = -1) : Drawable() {
    private val stroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        style = Paint.Style.STROKE
        strokeCap = Paint.Cap.ROUND
        strokeJoin = Paint.Join.ROUND
        this.color = color
    }
    private val fill = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL; this.color = color }
    private val path = Path()
    private val rect = RectF()

    fun setColor(color: Int) {
        stroke.color = color
        fill.color = color
        invalidateSelf()
    }

    override fun getIntrinsicWidth(): Int = sizePx
    override fun getIntrinsicHeight(): Int = sizePx

    override fun draw(canvas: Canvas) {
        val b = bounds
        val side = minOf(b.width(), b.height()).toFloat()
        if (side <= 0f) return
        val u = side / 24f  // one grid unit
        canvas.save()
        canvas.translate(b.left + (b.width() - side) / 2f, b.top + (b.height() - side) / 2f)
        canvas.scale(u, u)
        stroke.strokeWidth = 1.9f
        when (icon) {
            Icon.GAMES -> {
                // Four tiles: a library grid.
                for ((x, y) in listOf(4f to 4f, 13.5f to 4f, 4f to 13.5f, 13.5f to 13.5f)) round(canvas, x, y, x + 6.5f, y + 6.5f, 1.8f)
            }
            Icon.COMPONENTS -> {
                // A box seen from a corner: packages.
                path.reset()
                path.moveTo(12f, 3f); path.lineTo(20f, 7.5f); path.lineTo(20f, 16.5f); path.lineTo(12f, 21f)
                path.lineTo(4f, 16.5f); path.lineTo(4f, 7.5f); path.close()
                path.moveTo(4f, 7.5f); path.lineTo(12f, 12f); path.lineTo(20f, 7.5f)
                path.moveTo(12f, 12f); path.lineTo(12f, 21f)
                canvas.drawPath(path, stroke)
            }
            Icon.SETTINGS -> {
                // Three sliders.
                for ((y, knob) in listOf(6.5f to 15f, 12f to 8.5f, 17.5f to 13f)) {
                    canvas.drawLine(4f, y, 20f, y, stroke)
                    canvas.drawCircle(knob, y, 2.4f, fill)
                }
            }
            Icon.PLAY -> {
                path.reset()
                path.moveTo(8f, 5.5f); path.lineTo(18.5f, 12f); path.lineTo(8f, 18.5f); path.close()
                canvas.drawPath(path, stroke)
            }
            Icon.DISPLAY -> {
                round(canvas, 3.5f, 5f, 20.5f, 16f, 2f)
                canvas.drawLine(9f, 20f, 15f, 20f, stroke)
                canvas.drawLine(12f, 16f, 12f, 20f, stroke)
            }
            Icon.CHIP -> {
                round(canvas, 6.5f, 6.5f, 17.5f, 17.5f, 2f)
                round(canvas, 10f, 10f, 14f, 14f, 0.8f)
                for (p in listOf(9.5f, 14.5f)) {
                    canvas.drawLine(p, 3.5f, p, 6.5f, stroke); canvas.drawLine(p, 17.5f, p, 20.5f, stroke)
                    canvas.drawLine(3.5f, p, 6.5f, p, stroke); canvas.drawLine(17.5f, p, 20.5f, p, stroke)
                }
            }
            Icon.BUG -> {
                // A terminal prompt: the debug page.
                round(canvas, 3.5f, 5f, 20.5f, 19f, 2.2f)
                path.reset()
                path.moveTo(7.5f, 9.5f); path.lineTo(10.5f, 12f); path.lineTo(7.5f, 14.5f)
                canvas.drawPath(path, stroke)
                canvas.drawLine(12.5f, 14.5f, 16.5f, 14.5f, stroke)
            }
            Icon.LOG -> {
                round(canvas, 5f, 3.5f, 19f, 20.5f, 2.2f)
                for (y in listOf(8f, 12f, 16f)) canvas.drawLine(8.5f, y, if (y == 16f) 13f else 15.5f, y, stroke)
            }
            Icon.PLUS -> {
                canvas.drawLine(12f, 5f, 12f, 19f, stroke)
                canvas.drawLine(5f, 12f, 19f, 12f, stroke)
            }
            Icon.BACK -> {
                path.reset()
                path.moveTo(14.5f, 5.5f); path.lineTo(8f, 12f); path.lineTo(14.5f, 18.5f)
                canvas.drawPath(path, stroke)
            }
            Icon.FOLDER -> {
                path.reset()
                path.moveTo(3.5f, 7f); path.lineTo(3.5f, 18f); path.lineTo(20.5f, 18f); path.lineTo(20.5f, 8.5f)
                path.lineTo(12f, 8.5f); path.lineTo(10f, 6f); path.lineTo(4.5f, 6f); path.close()
                canvas.drawPath(path, stroke)
            }
            Icon.TRASH -> {
                canvas.drawLine(5f, 7f, 19f, 7f, stroke)
                canvas.drawLine(9.5f, 4.5f, 14.5f, 4.5f, stroke)
                path.reset()
                path.moveTo(6.5f, 7f); path.lineTo(7.5f, 19.5f); path.lineTo(16.5f, 19.5f); path.lineTo(17.5f, 7f)
                canvas.drawPath(path, stroke)
                canvas.drawLine(10.3f, 10.5f, 10.6f, 16f, stroke)
                canvas.drawLine(13.7f, 10.5f, 13.4f, 16f, stroke)
            }
            Icon.INFO -> {
                canvas.drawCircle(12f, 12f, 8.5f, stroke)
                canvas.drawLine(12f, 11f, 12f, 16.5f, stroke)
                canvas.drawCircle(12f, 7.8f, 1.1f, fill)
            }
            Icon.CHECK -> {
                path.reset()
                path.moveTo(5f, 12.5f); path.lineTo(10f, 17.5f); path.lineTo(19f, 7f)
                canvas.drawPath(path, stroke)
            }
            Icon.LIST -> {
                // Three rows, each a dot and a line: a list.
                for (y in listOf(6.5f, 12f, 17.5f)) {
                    canvas.drawCircle(5.2f, y, 1.3f, fill)
                    canvas.drawLine(9.5f, y, 20f, y, stroke)
                }
            }
            Icon.REFRESH -> {
                // Most of a circle, clockwise from the right to the upper right, with an arrowhead at that end pointing
                // along the turn (the earlier glyph put the head at the arc's start, pointing nowhere).
                rect.set(5f, 5f, 19f, 19f)
                canvas.drawArc(rect, 20f, 290f, false, stroke)
                path.reset()
                path.moveTo(16.8f, 3.0f); path.lineTo(17.2f, 7.2f); path.lineTo(13.0f, 7.6f)
                canvas.drawPath(path, stroke)
            }
            Icon.LOGOUT -> {
                // A door frame and an arrow leaving it.
                path.reset()
                path.moveTo(10.5f, 4.5f); path.lineTo(5.5f, 4.5f); path.lineTo(5.5f, 19.5f); path.lineTo(10.5f, 19.5f)
                canvas.drawPath(path, stroke)
                canvas.drawLine(10.5f, 12f, 19.5f, 12f, stroke)
                path.reset()
                path.moveTo(16f, 8.5f); path.lineTo(19.5f, 12f); path.lineTo(16f, 15.5f)
                canvas.drawPath(path, stroke)
            }
            Icon.PAUSE -> {
                canvas.drawLine(9f, 6f, 9f, 18f, stroke)
                canvas.drawLine(15f, 6f, 15f, 18f, stroke)
            }
            Icon.STORE -> {
                // A shopping bag.
                round(canvas, 5f, 8.5f, 19f, 20.5f, 2.2f)
                path.reset()
                path.moveTo(9f, 11.5f); path.lineTo(9f, 7f); path.cubicTo(9f, 2.8f, 15f, 2.8f, 15f, 7f); path.lineTo(15f, 11.5f)
                canvas.drawPath(path, stroke)
            }
            Icon.DOWNLOAD -> {
                canvas.drawLine(12f, 4f, 12f, 15f, stroke)
                path.reset()
                path.moveTo(7.5f, 11f); path.lineTo(12f, 15.5f); path.lineTo(16.5f, 11f)
                canvas.drawPath(path, stroke)
                canvas.drawLine(5f, 19.5f, 19f, 19.5f, stroke)
            }
            Icon.NETWORK -> {
                // A computer screen and two radio waves above its corner: a game that lives on a PC.
                round(canvas, 3f, 9.5f, 15f, 17.5f, 1.6f)
                canvas.drawLine(9f, 17.5f, 9f, 20.5f, stroke)
                canvas.drawLine(6f, 20.5f, 12f, 20.5f, stroke)
                canvas.drawCircle(18f, 9f, 1.2f, fill)
                rect.set(14.5f, 5.5f, 21.5f, 12.5f)
                canvas.drawArc(rect, 225f, 90f, false, stroke)
                rect.set(11.5f, 2.5f, 24.5f, 15.5f)
                canvas.drawArc(rect, 225f, 90f, false, stroke)
            }
            Icon.GAMEPAD -> {
                // A controller: a rounded body, a d-pad cross on the left, two buttons on the right.
                round(canvas, 2.5f, 7f, 21.5f, 17f, 5f)
                canvas.drawLine(6.2f, 12f, 10.2f, 12f, stroke)
                canvas.drawLine(8.2f, 10f, 8.2f, 14f, stroke)
                canvas.drawCircle(15f, 13.2f, 1.2f, fill)
                canvas.drawCircle(18f, 10.8f, 1.2f, fill)
            }
            Icon.CLOSE -> {
                canvas.drawLine(6.5f, 6.5f, 17.5f, 17.5f, stroke)
                canvas.drawLine(17.5f, 6.5f, 6.5f, 17.5f, stroke)
            }
            Icon.GAUGE -> {
                // A dial with its needle: the HUD's numbers.
                rect.set(3.5f, 5.5f, 20.5f, 22.5f)
                canvas.drawArc(rect, 180f, 180f, false, stroke)
                canvas.drawLine(3.5f, 14f, 20.5f, 14f, stroke)
                canvas.drawLine(12f, 14f, 15.8f, 8.8f, stroke)
                canvas.drawCircle(12f, 14f, 1.3f, fill)
            }
        }
        canvas.restore()
    }

    private fun round(canvas: Canvas, l: Float, t: Float, r: Float, b: Float, radius: Float) {
        rect.set(l, t, r, b)
        canvas.drawRoundRect(rect, radius, radius, stroke)
    }

    override fun setAlpha(alpha: Int) {
        stroke.alpha = alpha; fill.alpha = alpha
    }

    override fun setColorFilter(colorFilter: ColorFilter?) {
        stroke.colorFilter = colorFilter; fill.colorFilter = colorFilter
    }

    @Deprecated("Deprecated in Java")
    override fun getOpacity(): Int = PixelFormat.TRANSLUCENT
}
