package com.winlator.star.ui

import android.graphics.Bitmap
import android.graphics.BlurMaskFilter
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF
import android.graphics.Shader
import android.os.SystemClock
import androidx.compose.animation.AnimatedVisibility
import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.RepeatMode
import androidx.compose.animation.core.animateFloat
import androidx.compose.animation.core.infiniteRepeatable
import androidx.compose.animation.core.rememberInfiniteTransition
import androidx.compose.animation.core.tween
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Canvas
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.WindowInsets
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.safeDrawing
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.layout.windowInsetsPadding
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Button
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.draw.drawBehind
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.Shadow
import androidx.compose.ui.graphics.StrokeCap
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.graphics.drawscope.drawIntoCanvas
import androidx.compose.ui.graphics.drawscope.scale
import androidx.compose.ui.graphics.nativeCanvas
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.winlator.star.R
import com.winlator.star.core.Failure
import com.winlator.star.core.Phase
import com.winlator.star.core.PreloaderDetails
import com.winlator.star.core.PreloaderState
import com.winlator.star.core.PreloaderUi
import com.winlator.star.ui.deck.NunitoSansFamily
import com.winlator.star.ui.deck.SoraFamily
import com.winlator.star.ui.screens.SpecChipRows
import kotlinx.coroutines.delay

// The hero surface is always laid over a dark scrim, so text/accents use fixed light-on-dark
// values that read over any cover art rather than the ambient theme's surface colours.
private val HeroText = Color(0xFFF3F5F8)
private val HeroTextDim = Color(0xFFB6BCC6)
private val HeroAccent = Color(0xFF4C8DFF)

// The launch screen's ground, the exit screen's black.
private val Ink = Color(0xFF030307)
private val HintCyan = Color(0xFF5FE3FF)
private val NeonBorder = Brush.horizontalGradient(
    listOf(Color(NEON_PINK), Color(NEON_VIOLET), Color(NEON_BLUE), Color(NEON_CYAN)),
)

// Checklist and step-bar colours, row by row: the exit screen's pink-to-cyan run; the wait row repeats cyan.
private val StepColors = intArrayOf(NEON_PINK, NEON_VIOLET, NEON_BLUE, NEON_CYAN, NEON_CYAN)
private fun stepColor(i: Int): Int = StepColors.getOrElse(i) { NEON_CYAN }

/**
 * Full-bleed launch screen in the exit screen's neon style. The cover art fills the screen, darkened from the left
 * (a game with no cover gets the dark neon ground and the big gamepad mark); the logo sits top left, the details
 * card top right. Bottom left: the game name and component spec, the launch steps as a checklist (done, current,
 * still to come), the step bar, the not-frozen hint and Cancel launch; a failure card replaces the steps.
 * Shows/hides based on PreloaderState.ui. Place at the top of the host Compose hierarchy.
 */
@Composable
fun PreloaderOverlay() {
    val state by PreloaderState.ui.collectAsState()
    val ui = state ?: return

    // Centered status/shutdown screen — calm logo + message + slim indeterminate bar.
    if (ui.centered) {
        val message = ui.tailLabel.ifEmpty { ui.title }
        if (ui.exitSince > 0L) {
            ExitScreen(message, ui.exitSince, ui.coverArt, ui.hint)
        } else if (ui.linuxSteam) {
            val elapsed = if (ui.closingSince > 0L) closingClock(ui.closingSince) else ui.elapsed
            LinuxSteamStatus(message, ui.hint, elapsed, ui.percent)
        } else {
            CenteredStatus(message, ui.hint, ui.elapsed, ui.percent)
        }
        return
    }

    val art = ui.coverArt
    Box(modifier = Modifier.fillMaxSize().background(Ink)) {
        // --- Background: the cover art darkened from the left (the text side), or the neon ground. ---
        if (art != null) {
            Image(
                bitmap = art.asImageBitmap(),
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
            Box(
                Modifier.fillMaxSize().background(
                    Brush.horizontalGradient(
                        0.0f to Ink.copy(alpha = 0.94f),
                        0.40f to Ink.copy(alpha = 0.86f),
                        0.70f to Ink.copy(alpha = 0.38f),
                        1.0f to Ink.copy(alpha = 0.22f),
                    )
                ),
            )
            Box(
                Modifier.fillMaxSize().background(
                    Brush.verticalGradient(
                        0.0f to Color.Black.copy(alpha = 0.35f),
                        0.28f to Color.Black.copy(alpha = 0f),
                        0.72f to Color.Black.copy(alpha = 0f),
                        1.0f to Color.Black.copy(alpha = 0.55f),
                    )
                ),
            )
        } else {
            Box(Modifier.fillMaxSize().neonGlows())
        }

        BoxWithConstraints(Modifier.fillMaxSize().windowInsetsPadding(WindowInsets.safeDrawing)) {
            // Landscape with room for a second column: details card on the right, or the big mark.
            val wide = maxWidth >= 600.dp && maxWidth > maxHeight
            val details = ui.details
            val showDetails = wide && ui.phase != Phase.FAILED && details != null && details.hasAny
            val detailsWidth = minOf(300.dp, maxWidth * 0.33f)
            val columnWidth = if (wide) {
                minOf(492.dp, maxWidth - 28.dp - (if (showDetails) detailsWidth + 50.dp else 0.dp))
            } else {
                maxWidth - 56.dp
            }
            val showLogo = maxHeight >= 420.dp
            // Read here: the nested Box/Column scopes below cannot reach maxWidth/maxHeight.
            val markHeight = minOf(167.dp, maxHeight * 0.34f)
            val detailsMaxHeight = maxOf(maxHeight - 52.dp, 0.dp)
            val columnMaxHeight = maxOf(maxHeight - (if (showLogo) 64.dp else 20.dp) - 28.dp, 0.dp)

            if (art == null && wide && !showDetails) {
                Box(
                    contentAlignment = Alignment.Center,
                    modifier = Modifier.align(Alignment.CenterEnd).fillMaxHeight().fillMaxWidth(0.47f),
                ) {
                    NeonMark(markHeight)
                }
            }
            if (showLogo) {
                NeonLogo(25.dp, Modifier.align(Alignment.TopStart).padding(start = 28.dp, top = 20.dp))
            }

            // --- Right-side game details card. Only when the shortcut has details, never over the failure card. ---
            AnimatedVisibility(
                visible = showDetails,
                modifier = Modifier.align(Alignment.TopEnd).padding(top = 26.dp, end = 26.dp),
            ) {
                if (details != null) {
                    GameDetailsPanel(
                        details, ui.title, art ?: ui.icon,
                        Modifier.width(detailsWidth).heightIn(max = detailsMaxHeight),
                    )
                }
            }

            // --- Name, spec, checklist, step bar, hint and Cancel, anchored bottom left. Scrolls (from the bottom)
            // only when a short screen cannot fit it all. ---
            Column(
                modifier = Modifier
                    .align(Alignment.BottomStart)
                    .padding(start = 28.dp, bottom = 28.dp)
                    .width(maxOf(columnWidth, 0.dp))
                    .heightIn(max = columnMaxHeight)
                    .verticalScroll(rememberScrollState(), reverseScrolling = true),
            ) {
                if (ui.title.isNotEmpty()) {
                    FitTitle(ui.title)
                    // Component spec, mirrored 1:1 from the game card: the "container · resolution" meta
                    // line, then the same two chip rows (renderer · DXVK · frame-gen / driver · VKD3D ·
                    // backend) via the shared SpecChipRows.
                    val spec = ui.spec
                    if (spec != null) {
                        if (spec.meta.isNotEmpty()) {
                            Spacer(Modifier.height(5.dp))
                            Text(
                                text = spec.meta,
                                fontFamily = NunitoSansFamily,
                                fontWeight = FontWeight.SemiBold,
                                fontSize = 13.sp,
                                color = HeroTextDim,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                        SpecChipRows(
                            rendererLabel = spec.rendererLabel,
                            dxvkVersion = spec.dxvkVersion,
                            frameGenLabel = spec.frameGenLabel,
                            driverLabel = spec.driverLabel,
                            vkd3dVersion = spec.vkd3dVersion,
                            backendLabel = spec.backendLabel,
                            eosEnabled = spec.eosEnabled,
                        )
                    }
                    Spacer(Modifier.height(16.dp))
                }

                if (ui.phase == Phase.FAILED) {
                    FailureCard(ui.failure)
                } else {
                    LaunchChecklist(ui)
                    Spacer(Modifier.height(13.dp))
                    NeonPips(ui.stepIndex, ui.stepTotal, allDone = ui.phase == Phase.GUEST)
                    // Not-frozen reassurance line.
                    AnimatedVisibility(visible = ui.hint != null) {
                        Column {
                            Spacer(Modifier.height(11.dp))
                            Text(
                                text = ui.hint ?: "",
                                fontFamily = NunitoSansFamily,
                                fontWeight = FontWeight.SemiBold,
                                fontSize = 12.sp,
                                lineHeight = 16.sp,
                                color = HintCyan,
                                style = TextStyle(shadow = Shadow(Color.Black.copy(alpha = 0.9f), Offset.Zero, 10f)),
                            )
                        }
                    }
                    // Cancel launch — aborts the launch and tears down the game/container so the user is
                    // never stuck on the launch screen. Only during a real launch (not the shutdown message).
                    if (ui.cancellable) {
                        Spacer(Modifier.height(15.dp))
                        NeonCancelButton { PreloaderState.onCancel?.run() }
                    }
                }
            }
        }
    }
}

/** The no-cover ground: the exit screen's black with a faint pink glow top left and a cyan one bottom right. */
private fun Modifier.neonGlows(): Modifier = drawBehind {
    drawRect(Ink)
    fun glowAt(cx: Float, cy: Float, rx: Float, ry: Float, color: Color) {
        val c = Offset(cx, cy)
        scale(scaleX = 1f, scaleY = ry / rx, pivot = c) {
            drawCircle(
                Brush.radialGradient(0f to color, 1f to color.copy(alpha = 0f), center = c, radius = rx),
                radius = rx,
                center = c,
            )
        }
    }
    val w = size.width
    val h = size.height
    if (w <= 0f || h <= 0f) return@drawBehind
    glowAt(w * 0.14f, h * 0.18f, w * 0.42f, h * 0.35f, Color(0x1AFF2BD6))
    glowAt(w * 0.86f, h * 0.86f, w * 0.42f, h * 0.385f, Color(0x1A23D9FF))
}

/** The game name in Sora ExtraBold: 30 sp, shrunk (down to 22 sp) to fit one line, then wrapped to two. */
@Composable
private fun FitTitle(title: String) {
    BoxWithConstraints(Modifier.fillMaxWidth()) {
        val measurer = rememberTextMeasurer()
        val widthPx = with(LocalDensity.current) { maxWidth.toPx() }
        val base = TextStyle(fontFamily = SoraFamily, fontWeight = FontWeight.ExtraBold, fontSize = 30.sp)
        val fontSize = remember(title, widthPx) {
            val w = measurer.measure(title, base, softWrap = false, maxLines = 1).size.width
            if (w <= 0 || w <= widthPx) 30f else maxOf(22f, 30f * widthPx / w)
        }
        Text(
            text = title,
            style = base.copy(fontSize = fontSize.sp, lineHeight = (fontSize * 1.15f).sp),
            color = Color.White,
            maxLines = 2,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

private enum class StepState { DONE, CURRENT, TODO }

/**
 * Every launch step with the wait for the game as the last row: done steps ticked in their colour, the current one
 * spinning with its live label, the rest faint. Planned names come from [PreloaderUi.stepRows].
 */
@Composable
private fun LaunchChecklist(ui: PreloaderUi) {
    val guest = ui.phase == Phase.GUEST
    Column(verticalArrangement = Arrangement.spacedBy(7.5.dp)) {
        for (i in 0..ui.stepTotal) {
            val n = i + 1
            val tail = n > ui.stepTotal
            val planned = ui.stepRows.getOrNull(i).orEmpty()
            val state = when {
                tail -> if (guest) StepState.CURRENT else StepState.TODO
                guest || n < ui.stepIndex -> StepState.DONE
                n == ui.stepIndex -> StepState.CURRENT
                else -> StepState.TODO
            }
            val label = when {
                tail && guest -> ui.tailLabel.ifEmpty { planned }
                !tail && state == StepState.CURRENT -> ui.stepLabel.ifEmpty { planned }
                else -> planned
            }
            if (label.isNotEmpty()) ChecklistRow(label, state, stepColor(i))
        }
    }
}

@Composable
private fun ChecklistRow(label: String, state: StepState, color: Int) {
    Row(verticalAlignment = Alignment.CenterVertically) {
        if (state == StepState.CURRENT) NeonSpinner(18.5.dp) else StepDot(state == StepState.DONE, color, 18.5.dp)
        Spacer(Modifier.width(9.5.dp))
        val glowPx = with(LocalDensity.current) { 6.5.dp.toPx() }
        Text(
            text = label,
            fontFamily = NunitoSansFamily,
            fontWeight = FontWeight.SemiBold,
            fontSize = 13.sp,
            color = when (state) {
                StepState.DONE -> Color(0xB3F1F3F8)
                StepState.CURRENT -> Color.White
                StepState.TODO -> Color(0x4DF1F3F8)
            },
            style = if (state == StepState.CURRENT) {
                TextStyle(shadow = Shadow(Color(0xBF9A3BFF), Offset.Zero, glowPx))
            } else TextStyle.Default,
            maxLines = 1,
            overflow = TextOverflow.Ellipsis,
        )
    }
}

/** A finished step (a glowing dot in the step's colour with a white tick) or one still to come (a faint ring). */
@Composable
private fun StepDot(done: Boolean, color: Int, diameter: Dp) {
    val paint = remember { Paint(Paint.ANTI_ALIAS_FLAG) }
    val path = remember { Path() }
    Canvas(Modifier.size(diameter)) {
        val d = size.minDimension
        val c = d / 2f
        drawIntoCanvas {
            val cv = it.nativeCanvas
            paint.reset(); paint.isAntiAlias = true
            if (done) {
                paint.style = Paint.Style.FILL
                paint.color = color
                glow(paint, d * 0.18f, 200) { cv.drawCircle(c, c, c, paint) }
                // The tick, in a 24-unit box filling 60 % of the dot.
                val k = d * 0.6f / 24f
                val o = d * 0.2f
                path.reset()
                path.moveTo(o + 5f * k, o + 12.5f * k)
                path.lineTo(o + 9.5f * k, o + 17f * k)
                path.lineTo(o + 19f * k, o + 7.5f * k)
                paint.style = Paint.Style.STROKE
                paint.strokeWidth = 3.2f * k
                paint.strokeCap = Paint.Cap.ROUND
                paint.strokeJoin = Paint.Join.ROUND
                paint.color = 0xFFFFFFFF.toInt()
                cv.drawPath(path, paint)
            } else {
                val stroke = d * 0.075f
                paint.style = Paint.Style.STROKE
                paint.strokeWidth = stroke
                paint.color = 0x2EFFFFFF
                cv.drawCircle(c, c, c - stroke / 2f, paint)
            }
        }
    }
}

/** The current step's spinner: a pink-to-cyan arc turning once a second over a faint ring. */
@Composable
private fun NeonSpinner(diameter: Dp) {
    val transition = rememberInfiniteTransition(label = "spin")
    val angle by transition.animateFloat(
        initialValue = 0f,
        targetValue = 360f,
        animationSpec = infiniteRepeatable(tween(1000, easing = LinearEasing)),
        label = "spinAngle",
    )
    val paint = remember { Paint(Paint.ANTI_ALIAS_FLAG) }
    Canvas(Modifier.size(diameter)) {
        val d = size.minDimension
        val k = d / 48f
        val c = d / 2f
        val r = 18f * k
        drawIntoCanvas {
            val cv = it.nativeCanvas
            paint.reset(); paint.isAntiAlias = true
            paint.style = Paint.Style.STROKE
            paint.strokeWidth = 5f * k
            paint.color = 0x1FFFFFFF
            cv.drawCircle(c, c, r, paint)
            cv.save()
            cv.rotate(angle, c, c)
            paint.strokeCap = Paint.Cap.ROUND
            paint.shader = LinearGradient(0f, 0f, d, d, NEON_PINK, NEON_CYAN, Shader.TileMode.CLAMP)
            val oval = RectF(c - r, c - r, c + r, c + r)
            glow(paint, 2.5f * k, 180) { cv.drawArc(oval, -90f, 140f, false, paint) }
            cv.restore()
        }
    }
}

/** The step bar: one segment per step in the checklist's colours; done glow, the current one pulses. */
@Composable
private fun NeonPips(stepIndex: Int, stepTotal: Int, allDone: Boolean) {
    val transition = rememberInfiniteTransition(label = "pips")
    val pulse by transition.animateFloat(
        initialValue = 0.35f,
        targetValue = 1f,
        animationSpec = infiniteRepeatable(tween(1100), RepeatMode.Reverse),
        label = "pipPulse",
    )
    val paint = remember { Paint(Paint.ANTI_ALIAS_FLAG) }
    Canvas(Modifier.fillMaxWidth().height(10.dp)) {
        if (stepTotal <= 0) return@Canvas
        val gap = 5.5.dp.toPx()
        val h = 4.6.dp.toPx()
        val w = (size.width - gap * (stepTotal - 1)) / stepTotal
        if (w <= 0f) return@Canvas
        val top = (size.height - h) / 2f
        val blur = BlurMaskFilter(4.dp.toPx(), BlurMaskFilter.Blur.NORMAL)
        drawIntoCanvas {
            val cv = it.nativeCanvas
            for (i in 0 until stepTotal) {
                val n = i + 1
                val left = i * (w + gap)
                val r = RectF(left, top, left + w, top + h)
                paint.reset(); paint.isAntiAlias = true
                paint.style = Paint.Style.FILL
                val done = allDone || n < stepIndex
                val current = !allDone && n == stepIndex
                if (done || current) {
                    val a = if (current) pulse else 1f
                    paint.color = stepColor(i)
                    paint.maskFilter = blur
                    paint.alpha = (200 * a).toInt()
                    cv.drawRoundRect(r, h / 2f, h / 2f, paint)
                    paint.maskFilter = null
                    paint.alpha = (255 * a).toInt()
                    cv.drawRoundRect(r, h / 2f, h / 2f, paint)
                } else {
                    paint.color = 0x1FFFFFFF
                    cv.drawRoundRect(r, h / 2f, h / 2f, paint)
                }
            }
        }
    }
}

/** Cancel launch as a dark pill with the pink-to-cyan edge and a soft violet glow. */
@Composable
private fun NeonCancelButton(onClick: () -> Unit) {
    val shape = RoundedCornerShape(50)
    val glowPaint = remember { Paint(Paint.ANTI_ALIAS_FLAG) }
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier
            .height(39.dp)
            .drawBehind {
                drawIntoCanvas {
                    glowPaint.reset(); glowPaint.isAntiAlias = true
                    glowPaint.style = Paint.Style.STROKE
                    glowPaint.strokeWidth = 1.5.dp.toPx()
                    glowPaint.color = 0x739A3BFF
                    glowPaint.maskFilter = BlurMaskFilter(7.dp.toPx(), BlurMaskFilter.Blur.NORMAL)
                    val rad = size.height / 2f
                    it.nativeCanvas.drawRoundRect(0f, 0f, size.width, size.height, rad, rad, glowPaint)
                }
            }
            .clip(shape)
            .background(Color(0xFF07070E))
            .border(1.4.dp, NeonBorder, shape)
            .clickable(onClick = onClick)
            .padding(horizontal = 21.dp),
    ) {
        Text(
            text = "Cancel launch",
            fontFamily = NunitoSansFamily,
            fontWeight = FontWeight.Bold,
            fontSize = 16.sp,
            color = HeroText,
        )
    }
}

/**
 * Full-bleed "working…" screen for shutdown and other indeterminate operations (backup, restore,
 * install, create-container). The branded Bannerlator neon art fills the screen behind a scrim; the
 * message + slim indeterminate bar sit low so they clear the centered logo art above.
 */
@Composable
private fun CenteredStatus(message: String, subMessage: String? = null, elapsed: String? = null, percent: Int = -1) {
    Box(
        modifier = Modifier
            .fillMaxSize()
            .background(Color(0xFF07070B)),
    ) {
        // Fit (not Crop) so the artwork's outline border is fully visible, letterboxed on the ground.
        Image(
            painter = painterResource(R.drawable.shutdown_bg),
            contentDescription = null,
            contentScale = ContentScale.Fit,
            modifier = Modifier.fillMaxSize(),
        )
        // Darken overall a touch and heavily at the bottom so the status text stays legible.
        Box(
            modifier = Modifier
                .fillMaxSize()
                .background(
                    Brush.verticalGradient(
                        0.0f to Color.Black.copy(alpha = 0.30f),
                        0.45f to Color.Black.copy(alpha = 0.28f),
                        0.78f to Color.Black.copy(alpha = 0.62f),
                        1.0f to Color.Black.copy(alpha = 0.90f),
                    )
                ),
        )
        StatusReadout(
            message, subMessage, elapsed, percent,
            Modifier.align(Alignment.BottomCenter).windowInsetsPadding(WindowInsets.safeDrawing),
        )
    }
}

/**
 * The Linux Steam session's loading screen: plain black, with the Steam (Linux) entry's own art centered above the same readout as [CenteredStatus].
 * The art is the capsule the entry's games-list card and cover use (R.drawable.steam_tile).
 * Its ground is pure black, so it sits on the page without a visible edge.
 */
@Composable
private fun LinuxSteamStatus(message: String, subMessage: String?, elapsed: String?, percent: Int) {
    Column(
        horizontalAlignment = Alignment.CenterHorizontally,
        modifier = Modifier
            .fillMaxSize()
            .background(Color.Black)
            .windowInsetsPadding(WindowInsets.safeDrawing),
    ) {
        // The art takes whatever height the readout leaves, keeping its aspect ratio.
        // Capped in width so it stays a logo on a tablet, and shrunk by height in landscape.
        Box(
            contentAlignment = Alignment.Center,
            modifier = Modifier
                .weight(1f)
                .fillMaxWidth()
                .padding(16.dp),
        ) {
            Image(
                painter = painterResource(R.drawable.steam_tile),
                contentDescription = null,
                contentScale = ContentScale.Fit,
                modifier = Modifier
                    .widthIn(max = 420.dp)
                    .aspectRatio(550f / 346f),
            )
        }
        StatusReadout(message, subMessage, elapsed, percent)
    }
}

/**
 * The Linux Steam page's clock while the session closes, in the same form as the loading screen's.
 * It is counted here because nothing drives the page from the session log once the close has begun.
 */
@Composable
private fun closingClock(since: Long): String {
    val seconds by produceState(closingSeconds(since), since) {
        while (true) {
            delay(500)
            value = closingSeconds(since)
        }
    }
    return String.format(java.util.Locale.US, "%d:%02d elapsed · still working", seconds / 60, seconds % 60)
}

private fun closingSeconds(since: Long): Long = maxOf(0L, SystemClock.elapsedRealtime() - since) / 1000

/** The centered screens' message, live sub-status, progress bar and clock, bottom-up in that order. */
@Composable
private fun StatusReadout(
    message: String,
    subMessage: String?,
    elapsed: String?,
    percent: Int,
    modifier: Modifier = Modifier,
) {
    Column(
        horizontalAlignment = Alignment.CenterHorizontally,
        modifier = modifier
            .padding(horizontal = 28.dp)
            .padding(bottom = 46.dp),
    ) {
        if (message.isNotEmpty()) {
            Text(
                text = message,
                style = MaterialTheme.typography.headlineMedium,
                fontWeight = FontWeight.Bold,
                color = HeroText,
            )
            Spacer(Modifier.height(if (!subMessage.isNullOrEmpty()) 8.dp else 20.dp))
        }
        // Live sub-status (e.g. "Backing up your saves…" / "Uploading: <file>") — lets slow
        // operations like the GOG cloud upload show they're actively working, not frozen.
        AnimatedVisibility(visible = !subMessage.isNullOrEmpty()) {
            Column(horizontalAlignment = Alignment.CenterHorizontally) {
                Text(
                    text = subMessage ?: "",
                    style = MaterialTheme.typography.bodyMedium,
                    color = HeroText.copy(alpha = 0.75f),
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                Spacer(Modifier.height(16.dp))
            }
        }
        // Determinate while something measurable is happening (the Steam client's download,
        // read out of the session log), the slim indeterminate bar otherwise.
        val barModifier = Modifier
            .width(190.dp)
            .height(5.dp)
            .clip(RoundedCornerShape(4.dp))
        if (percent >= 0) {
            LinearProgressIndicator(
                progress = { percent.coerceIn(0, 100) / 100f },
                color = HeroAccent,
                trackColor = Color.White.copy(alpha = 0.16f),
                strokeCap = StrokeCap.Round,
                modifier = barModifier,
            )
        } else {
            LinearProgressIndicator(
                color = HeroAccent,
                trackColor = Color.White.copy(alpha = 0.16f),
                strokeCap = StrokeCap.Round,
                modifier = barModifier,
            )
        }
        // The clock: a first run is minutes of nothing on screen, and a number that keeps
        // moving is what separates "still working" from "hung" for the person watching.
        AnimatedVisibility(visible = !elapsed.isNullOrEmpty()) {
            Text(
                text = elapsed ?: "",
                style = MaterialTheme.typography.bodySmall,
                color = HeroText.copy(alpha = 0.55f),
                modifier = Modifier.padding(top = 10.dp),
            )
        }
    }
}

/**
 * Right-side details card for the launch screen, in the exit card's neon frame: a small cover, the game name, a
 * release-year + Metacritic row, the genres, then the short description. Height-capped and scrollable so long
 * descriptions never overflow.
 */
@Composable
private fun GameDetailsPanel(details: PreloaderDetails, title: String, cover: Bitmap?, modifier: Modifier = Modifier) {
    Column(
        modifier = modifier
            .neonFrame(0.53.dp, fillAlpha = 0.84f)
            .verticalScroll(rememberScrollState())
            .padding(horizontal = 16.dp, vertical = 15.dp),
        verticalArrangement = Arrangement.spacedBy(6.5.dp),
    ) {
        if (cover != null) {
            Image(
                bitmap = cover.asImageBitmap(),
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier
                    .size(width = 79.dp, height = 118.dp)
                    .clip(RoundedCornerShape(6.5.dp))
                    .border(1.dp, Color.White.copy(alpha = 0.12f), RoundedCornerShape(6.5.dp)),
            )
        }
        if (title.isNotEmpty()) {
            Text(
                text = title,
                fontFamily = SoraFamily,
                fontWeight = FontWeight.ExtraBold,
                fontSize = 17.sp,
                lineHeight = 20.sp,
                color = HeroText,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }
        // Release year · Metacritic pill.
        if (!details.releaseYear.isNullOrEmpty() || details.metacritic != null) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                if (!details.releaseYear.isNullOrEmpty()) {
                    Text(
                        text = details.releaseYear,
                        fontFamily = NunitoSansFamily,
                        fontWeight = FontWeight.SemiBold,
                        fontSize = 12.sp,
                        color = HeroTextDim,
                    )
                    if (details.metacritic != null) Spacer(Modifier.width(7.5.dp))
                }
                details.metacritic?.let { MetacriticPill(it) }
            }
        }
        if (details.genres.isNotEmpty()) {
            Text(
                text = details.genres.joinToString(" · "),
                fontFamily = NunitoSansFamily,
                fontWeight = FontWeight.SemiBold,
                fontSize = 11.sp,
                color = Color(NEON_CYAN),
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
        }
        if (!details.description.isNullOrBlank()) {
            Text(
                text = details.description,
                fontFamily = NunitoSansFamily,
                fontWeight = FontWeight.Normal,
                fontSize = 11.sp,
                lineHeight = 16.sp,
                color = HeroTextDim,
                maxLines = 8,
                overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

/** Small Metacritic score badge, coloured green/amber/red by the usual 75/50 thresholds. */
@Composable
private fun MetacriticPill(score: Int) {
    val bg = when {
        score >= 75 -> Color(0xFF6AB04C)
        score >= 50 -> Color(0xFFE1A100)
        else -> Color(0xFFEB4D4B)
    }
    Surface(color = bg, shape = RoundedCornerShape(4.dp)) {
        Text(
            text = score.toString(),
            fontFamily = NunitoSansFamily,
            fontWeight = FontWeight.ExtraBold,
            fontSize = 10.sp,
            color = Color.White,
            modifier = Modifier.padding(horizontal = 5.dp, vertical = 1.dp),
        )
    }
}

/**
 * One-line help for the failure card's extra actions, keyed on the label the activity sends
 * ([com.winlator.star.core.FailureAction] carries no copy of its own). Unknown labels get a
 * neutral line rather than nothing, so a new action is never left unexplained.
 */
private fun actionHelp(label: String): String = when (label) {
    "Retry" -> "runs the Steam checks again and relaunches the game through SteamLite."
    "Launch with Goldberg" -> "relaunches offline with the stand-in Steam — no online play, no VAC."
    "Launch anyway" -> "starts the game now; it may stay on a black screen until the service is back."
    "Keep going" -> "ignores this and keeps waiting for the game; online features may not work."
    else -> "does what it says; the log folder has the details if it doesn't help."
}

/** The launch popup's corner "?" (LaunchMethodSheet.HelpDot), on the card's primary accent. */
@Composable
private fun ActionHelpDot(highlighted: Boolean, onClick: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    Box(
        Modifier.size(16.dp).clip(CircleShape)
            .background(if (highlighted) cs.primary.copy(alpha = 0.16f) else cs.surfaceVariant)
            .border(1.dp, if (highlighted) cs.primary.copy(alpha = 0.55f) else cs.outline, CircleShape)
            .clickable(onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        Text(
            "?",
            style = MaterialTheme.typography.labelSmall,
            fontSize = 10.sp,
            color = if (highlighted) cs.primary else cs.onSurfaceVariant,
            fontWeight = FontWeight.Bold,
        )
    }
}

/** Dark amber: white text on it stays readable in every theme. */
private val WarningTag = Color(0xFF8A5A00)

@Composable
private fun FailureCard(failure: Failure?) {
    failure ?: return
    Surface(
        color = MaterialTheme.colorScheme.surface,
        shape = RoundedCornerShape(14.dp),
        border = BorderStroke(0.5.dp, MaterialTheme.colorScheme.outline),
        shadowElevation = 8.dp,
        modifier = Modifier.fillMaxWidth(),
    ) {
        Column(modifier = Modifier.padding(18.dp)) {
            Surface(
                color = if (failure.warning) WarningTag else MaterialTheme.colorScheme.errorContainer,
                shape = RoundedCornerShape(999.dp),
            ) {
                Text(
                    text = "${if (failure.warning) "Warning" else "Failed"} · ${failure.stage}",
                    style = MaterialTheme.typography.labelSmall,
                    color = if (failure.warning) Color.White else MaterialTheme.colorScheme.onErrorContainer,
                    modifier = Modifier.padding(horizontal = 10.dp, vertical = 3.dp),
                )
            }
            Spacer(Modifier.height(12.dp))
            Text(
                text = failure.what,
                style = MaterialTheme.typography.titleSmall,
                fontWeight = FontWeight.Bold,
                color = MaterialTheme.colorScheme.onSurface,
            )
            if (!failure.detail.isNullOrEmpty()) {
                Spacer(Modifier.height(6.dp))
                Text(
                    text = failure.detail,
                    style = MaterialTheme.typography.bodySmall,
                    fontFamily = FontFamily.Monospace,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
            Spacer(Modifier.height(14.dp))
            // Extra actions (SteamLite: "Retry" / "Launch with Goldberg") sit on their own row so
            // the standard Close / Open-log pair below never reflows. A "?" at the row's start
            // toggles a one-line-per-button explainer (keyed on this failure so it resets per card).
            if (failure.actions.isNotEmpty()) {
                var showActionHelp by remember(failure) { mutableStateOf(false) }
                Row(
                    horizontalArrangement = Arrangement.End,
                    verticalAlignment = Alignment.CenterVertically,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    ActionHelpDot(highlighted = showActionHelp) { showActionHelp = !showActionHelp }
                    Spacer(Modifier.weight(1f))
                    failure.actions.forEachIndexed { i, a ->
                        if (i > 0) Spacer(Modifier.width(8.dp))
                        if (a.primary) Button(onClick = { a.run.run() }) { Text(a.label) }
                        else OutlinedButton(onClick = { a.run.run() }) { Text(a.label) }
                    }
                    if (failure.warning) {
                        Spacer(Modifier.width(8.dp))
                        Button(onClick = { PreloaderState.close() }) { Text("Close") }
                    }
                }
                if (showActionHelp) {
                    Spacer(Modifier.height(8.dp))
                    Box(
                        Modifier.fillMaxWidth()
                            .clip(RoundedCornerShape(8.dp))
                            .background(MaterialTheme.colorScheme.surfaceVariant)
                            .border(1.dp, MaterialTheme.colorScheme.primary.copy(alpha = 0.35f), RoundedCornerShape(8.dp))
                            .clickable { showActionHelp = false }
                            .padding(horizontal = 10.dp, vertical = 8.dp),
                    ) {
                        Text(
                            text = failure.actions.joinToString("\n") { "${it.label} — ${actionHelp(it.label)}" },
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurface,
                        )
                    }
                }
                if (!failure.warning) Spacer(Modifier.height(10.dp))
            }
            if (failure.warning) return@Column
            if (failure.loggingEnabled && !failure.logDir.isNullOrEmpty()) {
                Text(
                    text = "Log saved to ${failure.logDir}",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(12.dp))
                Row(horizontalArrangement = Arrangement.End, modifier = Modifier.fillMaxWidth()) {
                    OutlinedButton(onClick = { PreloaderState.onOpenLog?.run() }) {
                        Text("Open log folder")
                    }
                    Spacer(Modifier.width(8.dp))
                    Button(onClick = { PreloaderState.close() }) {
                        Text("Close")
                    }
                }
            } else if (failure.loggingEnabled) {
                // No log belongs to this card.
                Row(horizontalArrangement = Arrangement.End, modifier = Modifier.fillMaxWidth()) {
                    Button(onClick = { PreloaderState.close() }) {
                        Text("Close")
                    }
                }
            } else {
                Text(
                    text = "Enable logging in Settings → Logs and relaunch to capture the cause.",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(12.dp))
                Row(horizontalArrangement = Arrangement.End, modifier = Modifier.fillMaxWidth()) {
                    Button(onClick = { PreloaderState.close() }) {
                        Text("Close")
                    }
                }
            }
        }
    }
}
