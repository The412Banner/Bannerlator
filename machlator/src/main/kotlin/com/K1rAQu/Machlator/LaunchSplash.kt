package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.Shader
import android.os.Bundle
import android.os.SystemClock
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.animation.DecelerateInterpolator
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import java.lang.ref.WeakReference

/**
 * Full-screen launch splash shown when the Machlator app itself opens, replacing Android's bare round-icon
 * StartingWindow (Theme.Machlator sets a matching #08090D background with a transparent icon placeholder and removes
 * the system overlay on the first frame so this artwork appears seamlessly).
 */
object LaunchSplash {
    private const val ASSET_NAME = "splash_art.webp"
    private const val HOLD_MS = 1050L

    @Volatile
    private var shownInProcess = false
    private var cachedArt: WeakReference<Bitmap>? = null

    fun art(ctx: Context): Bitmap? {
        cachedArt?.get()?.takeIf { !it.isRecycled }?.let { return it }
        val bmp = runCatching {
            ctx.assets.open(ASSET_NAME).use { BitmapFactory.decodeStream(it) }
        }.getOrNull() ?: return null
        cachedArt = WeakReference(bmp)
        return bmp
    }

    fun attachIfNeeded(
        activity: Activity,
        host: FrameLayout,
        savedInstanceState: Bundle?,
        landscape: Boolean,
    ): LaunchSplashView? {
        // Drop the OS StartingWindow immediately when our first frame is ready so there is no double transition.
        runCatching {
            activity.splashScreen.setOnExitAnimationListener { it.remove() }
        }
        val intent = activity.intent
        val isLauncherStart = intent?.action == Intent.ACTION_MAIN
        val isInternalNav = intent?.hasExtra(LibraryActivity.EXTRA_TAB) == true ||
            intent?.getBooleanExtra(LibraryActivity.EXTRA_DOWNLOADS, false) == true
        if (savedInstanceState != null || isInternalNav || (shownInProcess && !isLauncherStart)) {
            return null
        }
        shownInProcess = true
        val view = LaunchSplashView(activity, landscape)
        host.addView(
            view,
            FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            ),
        )
        view.start(HOLD_MS)
        return view
    }
}

class LaunchSplashView(ctx: Context, landscape: Boolean) : FrameLayout(ctx) {
    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()
    private fun dpf(v: Float): Float = v * resources.displayMetrics.density

    private var dismissed = false
    private val dismissRunnable = Runnable { dismiss(durationMs = 320L) }

    /** Subtle animated indigo -> cyan accent pulse bar under the title / footer. */
    private class AccentPulseBar(ctx: Context) : View(ctx) {
        private val trackPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Ui.SURFACE_HI }
        private val glowPaint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val rect = RectF()
        private var lastW = 0f

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return
            val r = h / 2f
            rect.set(0f, 0f, w, h)
            canvas.drawRoundRect(rect, r, r, trackPaint)

            if (w != lastW) {
                lastW = w
                glowPaint.shader = LinearGradient(
                    0f, 0f, w, 0f,
                    intArrayOf(Ui.ACCENT, Ui.ACCENT2),
                    null,
                    Shader.TileMode.CLAMP,
                )
            }
            val t = (SystemClock.uptimeMillis() % 1400L) / 1400f
            val p = if (t < 0.5f) t * 2f else 2f - t * 2f
            val eased = p * p * (3f - 2f * p)
            val bw = w * 0.42f
            val x = (w - bw) * eased
            rect.set(x, 0f, x + bw, h)
            canvas.drawRoundRect(rect, r, r, glowPaint)
            if (isShown) postInvalidateOnAnimation()
        }
    }

    private val artView: View
    private val textBlock: LinearLayout
    private val footerBlock: LinearLayout?

    init {
        setBackgroundColor(Ui.BG_DEEP)
        isClickable = true
        isFocusable = true
        // Never hold up a player in a hurry: tapping anywhere fades the splash out right away.
        setOnClickListener { dismiss(durationMs = 200L) }

        val dm = resources.displayMetrics
        val wDp = (dm.widthPixels / dm.density).toInt()
        val hDp = (dm.heightPixels / dm.density).toInt()
        val version = runCatching {
            ctx.packageManager.getPackageInfo(ctx.packageName, 0).versionName
        }.getOrNull().orEmpty()

        val bmp = LaunchSplash.art(ctx)
        val artSizePx = if (landscape) {
            dp(minOf((hDp * 0.70f).toInt(), 248).coerceAtLeast(160))
        } else {
            dp(minOf(wDp - 40, (hDp * 0.44f).toInt(), 320).coerceAtLeast(190))
        }

        artView = if (bmp != null) {
            ImageView(ctx).apply {
                setImageBitmap(bmp)
                scaleType = ImageView.ScaleType.FIT_CENTER
            }
        } else {
            View(ctx)
        }

        val titleView = TextView(ctx).apply {
            text = "Machlator"
            setTextColor(Ui.TEXT)
            textSize = if (landscape) 30f else 31f
            typeface = Ui.BOLD
            letterSpacing = 0.01f
            gravity = if (landscape) Gravity.START else Gravity.CENTER
        }
        val subtitleView = TextView(ctx).apply {
            text = tr("Apple Silicon games on Android", "Игры для Apple Silicon на Android", "Ігри для Apple Silicon на Android")
            setTextColor(Ui.MUTED)
            textSize = 14f
            typeface = Ui.REGULAR
            gravity = if (landscape) Gravity.START else Gravity.CENTER
            setPadding(0, dp(5), 0, 0)
        }

        if (landscape) {
            footerBlock = null
            textBlock = LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(20), 0, 0, 0)
                addView(titleView)
                addView(subtitleView)
                addView(
                    AccentPulseBar(ctx),
                    LinearLayout.LayoutParams(dp(116), dp(3)).apply { topMargin = dp(16) },
                )
                if (version.isNotEmpty()) {
                    addView(TextView(ctx).apply {
                        text = "v$version"
                        setTextColor(Ui.DIM)
                        textSize = 12f
                        typeface = Ui.MEDIUM
                        setPadding(0, dp(10), 0, 0)
                    })
                }
            }
            val centerRow = LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER
                addView(artView, LinearLayout.LayoutParams(artSizePx, artSizePx))
                addView(textBlock, LinearLayout.LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT))
            }
            addView(
                centerRow,
                LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER),
            )
        } else {
            textBlock = LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                setPadding(dp(24), dp(6), dp(24), 0)
                addView(titleView)
                addView(subtitleView)
            }
            val centerCol = LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                addView(artView, LinearLayout.LayoutParams(artSizePx, artSizePx))
                addView(textBlock)
            }
            addView(
                centerCol,
                LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.CENTER).apply {
                    bottomMargin = dp(24)
                },
            )
            footerBlock = LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                addView(AccentPulseBar(ctx), LinearLayout.LayoutParams(dp(108), dp(3)))
                if (version.isNotEmpty()) {
                    addView(TextView(ctx).apply {
                        text = "v$version"
                        setTextColor(Ui.DIM)
                        textSize = 12f
                        typeface = Ui.MEDIUM
                        gravity = Gravity.CENTER
                        setPadding(0, dp(10), 0, 0)
                    })
                }
            }
            addView(
                footerBlock,
                LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL).apply {
                    bottomMargin = dp(28)
                },
            )
        }
    }

    fun applyBarInsets(left: Int, top: Int, right: Int, bottom: Int) {
        setPadding(left, top, right, 0)
        footerBlock?.let { footer ->
            val lp = footer.layoutParams as? LayoutParams ?: return
            lp.bottomMargin = bottom + dp(24)
            footer.layoutParams = lp
        }
    }

    fun start(holdMs: Long) {
        val ease = DecelerateInterpolator(1.8f)
        artView.alpha = 0f
        artView.scaleX = 0.93f
        artView.scaleY = 0.93f
        artView.animate()
            .alpha(1f)
            .scaleX(1f)
            .scaleY(1f)
            .setDuration(340L)
            .setInterpolator(ease)
            .start()

        textBlock.alpha = 0f
        textBlock.translationY = dpf(8f)
        textBlock.animate()
            .alpha(1f)
            .translationY(0f)
            .setStartDelay(65L)
            .setDuration(290L)
            .setInterpolator(ease)
            .start()

        footerBlock?.let { footer ->
            footer.alpha = 0f
            footer.animate()
                .alpha(1f)
                .setStartDelay(110L)
                .setDuration(260L)
                .start()
        }

        postDelayed(dismissRunnable, holdMs)
    }

    fun dismiss(durationMs: Long) {
        if (dismissed) return
        dismissed = true
        removeCallbacks(dismissRunnable)
        // Let touches reach the library immediately while the splash finishes fading out.
        isClickable = false
        isFocusable = false
        animate()
            .alpha(0f)
            .setDuration(durationMs)
            .withEndAction {
                visibility = GONE
                (parent as? ViewGroup)?.removeView(this)
            }
            .start()
    }

    override fun onDetachedFromWindow() {
        removeCallbacks(dismissRunnable)
        super.onDetachedFromWindow()
    }
}
