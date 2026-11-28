package com.winlator.star.ui

import android.graphics.BlurMaskFilter
import android.graphics.Canvas as NativeCanvas
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.layout.size
import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.drawWithCache
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.Dp
import androidx.core.content.res.ResourcesCompat
import com.winlator.star.R
import kotlin.math.max
import kotlin.math.min

// The neon pieces shared by the exit screen and the launch screen. Sizes are in the units of the 511 x 253
// exit-screen artwork; callers pass u = pixels per unit.
internal const val NEON_PINK = 0xFFFF2BD6.toInt()
internal const val NEON_VIOLET = 0xFF9A3BFF.toInt()
internal const val NEON_BLUE = 0xFF3D6BFF.toInt()
internal const val NEON_CYAN = 0xFF23D9FF.toInt()
internal const val NEON_ICE = 0xFFCDEBFF.toInt()
internal const val NEON_SKY = 0xFF79B4FF.toInt()

internal fun hGradient(x0: Float, x1: Float, vararg colors: Int): Shader =
    LinearGradient(x0, 0f, if (x1 > x0) x1 else x0 + 1f, 0f, colors, null, Shader.TileMode.CLAMP)

internal fun vGradient(y0: Float, y1: Float, vararg colors: Int): Shader =
    LinearGradient(0f, y0, 0f, if (y1 > y0) y1 else y0 + 1f, colors, null, Shader.TileMode.CLAMP)

/** Draws [block] twice: a soft blurred pass for the neon glow, then the crisp shape. */
internal inline fun glow(p: Paint, radius: Float, glowAlpha: Int, block: () -> Unit) {
    if (radius > 0f) {
        p.maskFilter = BlurMaskFilter(radius, BlurMaskFilter.Blur.NORMAL)
        p.alpha = glowAlpha
        block()
        p.maskFilter = null
    }
    p.alpha = 255
    block()
}

/** The card frame round [r]: dark fill, thin pink-to-cyan edge with a glow, chamfered corner brackets. */
internal fun drawNeonFrame(cv: NativeCanvas, r: RectF, u: Float, p: Paint, path: Path, fillAlpha: Float = 1f) {
    val radius = 15f * u
    p.reset(); p.isAntiAlias = true
    p.style = Paint.Style.FILL
    p.shader = vGradient(r.top, r.bottom, 0xFF0E0C1C.toInt(), 0xFF07070F.toInt(), 0xFF05050A.toInt())
    p.alpha = (255 * fillAlpha).toInt().coerceIn(0, 255)
    cv.drawRoundRect(r, radius, radius, p)

    // Thin frame, pink on the left to cyan on the right, with a soft glow.
    p.style = Paint.Style.STROKE
    p.shader = hGradient(r.left, r.right, NEON_PINK, NEON_VIOLET, NEON_BLUE, NEON_CYAN)
    p.strokeWidth = 1.6f * u
    glow(p, 5f * u, 150) { cv.drawRoundRect(r, radius, radius, p) }

    // Corner brackets: thick chamfered strokes, pink corners on the left, cyan on the right.
    p.strokeWidth = 3.6f * u
    p.strokeCap = Paint.Cap.ROUND
    p.strokeJoin = Paint.Join.ROUND
    val cut = 13f * u
    val longArm = min(96f * u, r.width() * 0.42f)
    val shortArm = min(46f * u, r.height() * 0.42f)
    fun bracket(x: Float, y: Float, dx: Float, dy: Float, color: Int) {
        path.reset()
        path.moveTo(x, y + dy * shortArm)
        path.lineTo(x, y + dy * cut)
        path.lineTo(x + dx * cut, y)
        path.lineTo(x + dx * longArm, y)
        p.shader = null
        p.color = color
        glow(p, 6f * u, 200) { cv.drawPath(path, p) }
    }
    bracket(r.left, r.top, 1f, 1f, NEON_PINK)
    bracket(r.left, r.bottom, 1f, -1f, NEON_PINK)
    bracket(r.right, r.top, -1f, 1f, NEON_CYAN)
    bracket(r.right, r.bottom, -1f, -1f, NEON_CYAN)
}

/** The gamepad mark (two chevrons round a controller) centred on [cx], [cy]. */
internal fun drawGamepadMark(cv: NativeCanvas, u: Float, p: Paint, path: Path, cx: Float, cy: Float) {
    fun s(v: Float) = v * u
    p.style = Paint.Style.FILL
    p.strokeCap = Paint.Cap.ROUND
    p.strokeJoin = Paint.Join.ROUND
    fun chevron(sign: Float, top: Int, bottom: Int) {
        path.reset()
        path.moveTo(cx + sign * s(24f), cy - s(32f))
        path.lineTo(cx + sign * s(49f), cy)
        path.lineTo(cx + sign * s(24f), cy + s(32f))
        path.lineTo(cx + sign * s(11f), cy + s(32f))
        path.lineTo(cx + sign * s(35f), cy)
        path.lineTo(cx + sign * s(11f), cy - s(32f))
        path.close()
        p.shader = vGradient(cy - s(32f), cy + s(32f), top, bottom)
        glow(p, s(5f), 170) { cv.drawPath(path, p) }
    }
    chevron(-1f, NEON_PINK, NEON_VIOLET)
    chevron(1f, NEON_ICE, NEON_SKY)
    // Controller body outline.
    p.style = Paint.Style.STROKE
    p.strokeWidth = s(3f)
    p.shader = hGradient(cx - s(28f), cx + s(28f), NEON_CYAN, NEON_BLUE)
    val pad = RectF(cx - s(28f), cy - s(15f), cx + s(28f), cy + s(15f))
    glow(p, s(4f), 170) { cv.drawRoundRect(pad, s(15f), s(15f), p) }
    // D-pad.
    p.shader = null
    p.color = NEON_CYAN
    p.strokeWidth = s(3.4f)
    glow(p, s(3f), 160) {
        cv.drawLine(cx - s(19.5f), cy, cx - s(6.5f), cy, p)
        cv.drawLine(cx - s(13f), cy - s(6.5f), cx - s(13f), cy + s(6.5f), p)
    }
    // Face buttons.
    p.color = NEON_PINK
    p.strokeWidth = s(1.7f)
    glow(p, s(2.5f), 160) {
        cv.drawCircle(cx + s(13f), cy - s(5.5f), s(2.6f), p)
        cv.drawCircle(cx + s(19f), cy, s(2.6f), p)
        cv.drawCircle(cx + s(13f), cy + s(5.5f), s(2.6f), p)
        cv.drawCircle(cx + s(7f), cy, s(2.6f), p)
    }
}

/** "Bannerlator" in the logo gradient, starting at [x], centred on [cy], [width] wide. */
internal fun drawWordmark(cv: NativeCanvas, u: Float, p: Paint, face: Typeface, x: Float, cy: Float, width: Float) {
    val name = "Bannerlator"
    p.style = Paint.Style.FILL
    p.typeface = face
    p.textAlign = Paint.Align.LEFT
    p.textSize = 40f * u
    p.textSize *= width / max(1f, p.measureText(name))
    val nameW = p.measureText(name)
    val fm = p.fontMetrics
    val base = cy - (fm.ascent + fm.descent) / 2f
    p.shader = hGradient(x, x + nameW, NEON_PINK, 0xFFC63BFF.toInt(), 0xFF6A5BFF.toInt(), 0xFF2F8CFF.toInt())
    glow(p, 5f * u, 140) { cv.drawText(name, x, base, p) }
}

/** The logo (gamepad mark + name), [height] tall; the artwork's 336 x 86 unit box round the mark and name. */
@Composable
internal fun NeonLogo(height: Dp, modifier: Modifier = Modifier) {
    val context = LocalContext.current
    val face = remember { ResourcesCompat.getFont(context, R.font.sora_extrabold) ?: Typeface.DEFAULT_BOLD }
    val paint = remember { Paint(Paint.ANTI_ALIAS_FLAG) }
    val path = remember { Path() }
    Canvas(modifier.size(width = height * (336f / 86f), height = height)) {
        val u = size.height / 86f
        drawIntoCanvas {
            val cv = it.nativeCanvas
            paint.reset(); paint.isAntiAlias = true
            cv.save()
            cv.translate(-96f * u, -62f * u)
            drawGamepadMark(cv, u, paint, path, 153f * u, 105f * u)
            drawWordmark(cv, u, paint, face, 212f * u, 105f * u, 214f * u)
            cv.restore()
        }
    }
}

/** The gamepad mark alone, [height] tall (a 110 x 76 unit box). */
@Composable
internal fun NeonMark(height: Dp, modifier: Modifier = Modifier) {
    val paint = remember { Paint(Paint.ANTI_ALIAS_FLAG) }
    val path = remember { Path() }
    Canvas(modifier.size(width = height * (110f / 76f), height = height)) {
        val u = size.height / 76f
        drawIntoCanvas {
            val cv = it.nativeCanvas
            paint.reset(); paint.isAntiAlias = true
            cv.save()
            cv.translate(-98f * u, -67f * u)
            drawGamepadMark(cv, u, paint, path, 153f * u, 105f * u)
            cv.restore()
        }
    }
}

/** Draws the card frame behind the content; [unit] = one artwork unit (stroke widths, corner size). */
internal fun Modifier.neonFrame(unit: Dp, fillAlpha: Float = 1f): Modifier = drawWithCache {
    val p = Paint(Paint.ANTI_ALIAS_FLAG)
    val path = Path()
    val u = unit.toPx()
    val rect = RectF(0f, 0f, size.width, size.height)
    onDrawBehind {
        drawIntoCanvas { drawNeonFrame(it.nativeCanvas, rect, u, p, path, fillAlpha) }
    }
}
