package com.winlator.star.ui

import android.graphics.Bitmap
import android.graphics.Canvas as NativeCanvas
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Typeface
import android.os.SystemClock
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.width
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.runtime.withFrameMillis
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.core.content.res.ResourcesCompat
import com.winlator.star.R
import kotlin.math.exp
import kotlin.math.max
import kotlin.math.min

// The exit screen is drawn, not a bitmap, so it stays sharp at any size. Geometry is in the units of the
// 511 x 253 reference artwork (neon card: gamepad mark + "Bannerlator", "Exiting...", a glowing bar).
private const val ART_W = 511f
private const val ART_H = 253f

private const val PINK = NEON_PINK
private const val VIOLET = NEON_VIOLET
private const val BLUE = NEON_BLUE
private const val CYAN = NEON_CYAN

private val Ground = Color(0xFF030307)
// The launch screen's hint colour (PreloaderOverlay HintCyan).
private const val HINT_CYAN = 0xFF5FE3FF.toInt()

/**
 * Bar position for [elapsedMs] since the exit began. How long the Wine shutdown takes is not known, so the bar
 * runs quickly to about 90 % and then creeps towards 98 %; the screen goes away when the session closes.
 */
internal fun exitProgress(elapsedMs: Long): Float {
    val t = max(0L, elapsedMs) / 1000f
    val fast = 0.90f * (1f - exp(-t / 0.9f))
    val creep = 0.08f * (1f - exp(-t / 8f))
    return (fast + creep).coerceIn(0f, 0.98f)
}

/**
 * Full-screen exit screen: the neon card centred on black, the bar filling while the session closes. With [art]
 * (the cover the launch screen showed) the card sits on that cover, dimmed. [hint] (save backup / cloud upload
 * progress) is a smaller cyan line under the bar.
 */
@Composable
fun ExitScreen(message: String, since: Long, art: Bitmap? = null, hint: String? = null) {
    val context = LocalContext.current
    val titleFace = remember { ResourcesCompat.getFont(context, R.font.sora_extrabold) ?: Typeface.DEFAULT_BOLD }
    val textFace = remember { ResourcesCompat.getFont(context, R.font.nunito_sans_semibold) ?: Typeface.DEFAULT }
    val paint = remember { Paint(Paint.ANTI_ALIAS_FLAG) }
    val path = remember { Path() }
    var now by remember { mutableLongStateOf(SystemClock.elapsedRealtime()) }
    LaunchedEffect(since) {
        while (true) withFrameMillis { now = SystemClock.elapsedRealtime() }
    }
    val progress = exitProgress(now - (if (since > 0L) since else now))
    // Kept across the per-frame recompositions the bar causes.
    val artImage = remember(art) { art?.asImageBitmap() }

    BoxWithConstraints(
        modifier = Modifier.fillMaxSize().background(Ground),
        contentAlignment = Alignment.Center,
    ) {
        if (artImage != null) {
            // The card is centred, so the cover is dimmed evenly, a little more at the top and bottom.
            Image(
                bitmap = artImage,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
            Box(Modifier.fillMaxSize().background(Ground.copy(alpha = 0.50f)))
            Box(
                Modifier.fillMaxSize().background(
                    Brush.verticalGradient(
                        0.0f to Color.Black.copy(alpha = 0.35f),
                        0.30f to Color.Black.copy(alpha = 0f),
                        0.70f to Color.Black.copy(alpha = 0f),
                        1.0f to Color.Black.copy(alpha = 0.45f),
                    )
                ),
            )
        }
        // About three quarters of the width in landscape, limited by the height; the artwork's shape.
        val cardWidth = min(maxWidth.value * 0.76f, maxHeight.value * 0.86f * ART_W / ART_H)
        Canvas(Modifier.width(cardWidth.dp).aspectRatio(ART_W / ART_H)) {
            val u = size.width / ART_W
            val cardFill = if (artImage != null) 0.90f else 1f
            drawIntoCanvas {
                drawExitArt(it.nativeCanvas, u, paint, path, titleFace, textFace, message, progress, cardFill, hint)
            }
        }
    }
}

private fun drawExitArt(
    cv: NativeCanvas, u: Float, p: Paint, path: Path,
    titleFace: Typeface, textFace: Typeface, message: String, progress: Float, cardFill: Float, hint: String?,
) {
    fun s(v: Float) = v * u
    val w = s(ART_W)
    val h = s(ART_H)

    // --- Card: frame, glowing edge and corner brackets (NeonArt) ---
    drawNeonFrame(cv, RectF(s(7f), s(7f), w - s(7f), h - s(7f)), u, p, path, cardFill)

    // --- Gamepad mark and name ---
    val cy = s(105f)
    drawGamepadMark(cv, u, p, path, s(153f), cy)
    drawWordmark(cv, u, p, titleFace, s(212f), cy, s(214f))

    // --- Message ---
    p.shader = null
    p.color = 0xFFF1F3F8.toInt()
    p.typeface = textFace
    p.textAlign = Paint.Align.CENTER
    p.textSize = s(19f)
    val mfm = p.fontMetrics
    val msgBase = s(170f) - (mfm.ascent + mfm.descent) / 2f
    glow(p, s(4f), 90) { cv.drawText(message, w / 2f, msgBase, p) }

    // --- Bar: an outlined pill track with a glowing gradient fill inside ---
    val bw = s(236f); val bh = s(15f)
    val bx = (w - bw) / 2f; val by = s(205f) - bh / 2f
    val track = RectF(bx, by, bx + bw, by + bh)
    p.textAlign = Paint.Align.LEFT
    p.style = Paint.Style.FILL
    p.color = 0xE0080A17.toInt()
    cv.drawRoundRect(track, bh / 2f, bh / 2f, p)
    p.style = Paint.Style.STROKE
    p.strokeWidth = s(1.4f)
    p.shader = hGradient(bx, bx + bw, 0xFF6A4BFF.toInt(), BLUE, CYAN)
    glow(p, s(3.5f), 150) { cv.drawRoundRect(track, bh / 2f, bh / 2f, p) }

    val inset = s(3.2f)
    val innerH = bh - 2f * inset
    val fillW = max(innerH, (bw - 2f * inset) * progress.coerceIn(0f, 1f))
    val fill = RectF(bx + inset, by + inset, bx + inset + fillW, by + bh - inset)
    p.style = Paint.Style.FILL
    p.shader = hGradient(fill.left, fill.right, PINK, VIOLET, BLUE, CYAN)
    glow(p, s(5f), 190) { cv.drawRoundRect(fill, innerH / 2f, innerH / 2f, p) }
    // Gloss on the upper half of the fill.
    p.shader = vGradient(fill.top, fill.centerY(), 0x66FFFFFF, 0x00FFFFFF)
    cv.drawRoundRect(RectF(fill.left + innerH * 0.3f, fill.top + s(0.6f), fill.right - innerH * 0.3f, fill.centerY()),
        innerH / 4f, innerH / 4f, p)
    // Bright head at the leading edge.
    p.shader = null
    p.color = 0xFFB8F4FF.toInt()
    glow(p, s(5f), 200) { cv.drawCircle(fill.right - innerH / 2f, fill.centerY(), innerH * 0.32f, p) }

    // --- Hint under the bar: shrunk to fit one line (down to 9.5 units), then cut with an ellipsis ---
    if (!hint.isNullOrBlank()) {
        p.color = HINT_CYAN
        p.typeface = textFace
        p.textAlign = Paint.Align.CENTER
        val maxW = s(440f)
        var size = s(12f)
        p.textSize = size
        while (p.measureText(hint) > maxW && size > s(9.5f)) {
            size -= s(0.5f)
            p.textSize = size
        }
        val text = if (p.measureText(hint) <= maxW) hint
            else hint.substring(0, p.breakText(hint, true, maxW - p.measureText("…"), null)).trimEnd() + "…"
        val hfm = p.fontMetrics
        val hintBase = s(231f) - (hfm.ascent + hfm.descent) / 2f
        glow(p, s(3f), 80) { cv.drawText(text, w / 2f, hintBase, p) }
    }
    p.reset()
}
