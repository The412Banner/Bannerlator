package com.winlator.star.macgames

import android.app.Activity
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.view.ViewGroup
import android.widget.FrameLayout
import androidx.compose.ui.platform.ComposeView
import androidx.compose.ui.platform.ViewCompositionStrategy
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.LifecycleRegistry
import androidx.lifecycle.setViewTreeLifecycleOwner
import androidx.savedstate.SavedStateRegistry
import androidx.savedstate.SavedStateRegistryController
import androidx.savedstate.SavedStateRegistryOwner
import androidx.savedstate.setViewTreeSavedStateRegistryOwner
import com.K1rAQu.Machlator.BannerlatorHost
import com.winlator.star.core.PreloaderState
import com.winlator.star.ui.PreloaderOverlay
import com.winlator.star.ui.theme.WinlatorTheme

/**
 * Bannerlator's launch and exit screens over a Mac game's screen (Machlator's GameActivity, its own ":game" process).
 * Registered by [com.winlator.star.BannerlatorApp] in that process; the game screen calls it (BannerlatorHost) when it
 * comes up, while the start works, at the game's first frame and when the way out begins.
 */
object MacGameScreen : BannerlatorHost.GameScreen {

    /** The game screen is a plain Activity: the Compose overlay gets its own lifecycle and saved-state owner. */
    private class Owner : LifecycleOwner, SavedStateRegistryOwner {
        private val registry = LifecycleRegistry(this)
        private val saved = SavedStateRegistryController.create(this)
        override val lifecycle: Lifecycle get() = registry
        override val savedStateRegistry: SavedStateRegistry get() = saved.savedStateRegistry
        fun start() {
            saved.performRestore(null)
            registry.currentState = Lifecycle.State.RESUMED
        }
        fun stop() {
            registry.currentState = Lifecycle.State.DESTROYED
        }
    }

    private var owner: Owner? = null
    private var view: ComposeView? = null
    private var cover: Bitmap? = null
    private var title = ""
    private var shownStep = 0

    override fun attach(activity: Activity, root: FrameLayout, title: String, coverPath: String, quit: Runnable) {
        this.title = title
        cover = coverPath.takeIf { it.isNotEmpty() }?.let { runCatching { BitmapFactory.decodeFile(it) }.getOrNull() }
        val o = Owner().also { it.start() }
        // Compose finds its lifecycle from the window's top views (the game's root, the decor view), not from the
        // overlay itself: a plain Activity has none there (first build crashed: "ViewTreeLifecycleOwner not found").
        for (owner in listOf(activity.window.decorView, root)) {
            owner.setViewTreeLifecycleOwner(o)
            owner.setViewTreeSavedStateRegistryOwner(o)
        }
        val v = ComposeView(activity).apply {
            setViewTreeLifecycleOwner(o)
            setViewTreeSavedStateRegistryOwner(o)
            setViewCompositionStrategy(ViewCompositionStrategy.DisposeOnDetachedFromWindow)
            setContent { WinlatorTheme { PreloaderOverlay() } }
            translationZ = 3000f
        }
        root.addView(v, FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        owner = o
        view = v
        shownStep = 0
        PreloaderState.onCancel = quit
        PreloaderState.showMac(title, cover)
        step(1, "Preparing the Mac game…")
    }

    private fun step(index: Int, label: String) {
        if (index > shownStep) shownStep = index
        PreloaderState.step(shownStep, if (index == shownStep) label else PreloaderState.ui.value?.stepLabel ?: label)
    }

    override fun progress(stage: Int, text: String) {
        if (!PreloaderState.isVisible() || PreloaderState.ui.value?.exitSince ?: 0L > 0L) return
        when (stage) {
            1, 2, 5, 6 -> step(3, text)
            3 -> step(4, text)
            4 -> PreloaderState.enterGuest("Waiting for $title to render…")
            else -> step(2, text)
        }
    }

    override fun firstFrame() {
        if (PreloaderState.ui.value?.exitSince ?: 0L > 0L) return
        PreloaderState.onCancel = null
        PreloaderState.hide()
    }

    override fun closing() {
        PreloaderState.onCancel = null
        PreloaderState.showExit("Closing $title", cover)
        view?.bringToFront()
    }
}
