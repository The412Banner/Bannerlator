package com.K1rAQu.Machlator

import android.app.Activity
import android.widget.FrameLayout

/** Bannerlator: this copy of Machlator runs inside Bannerlator ("Mac games"), not as its own app. */
object BannerlatorHost {
    const val EMBEDDED = true

    /** Set by Bannerlator's Mac game start: the game screen shows Bannerlator's launch and exit screens. */
    const val EXTRA_BL_LAUNCH = "bl_launch"
    /** The card's name and its cover file (Bannerlator's), for those screens. */
    const val EXTRA_BL_TITLE = "bl_title"
    const val EXTRA_BL_COVER = "bl_cover"

    /**
     * What Bannerlator draws over the game screen (registered by its Application in the game process). The game screen
     * calls these on its UI thread; every call is optional for the host to act on.
     */
    interface GameScreen {
        /** The game screen is up: show the launch screen over [root]; [quit] ends the game (the screen's Cancel). */
        fun attach(activity: Activity, root: FrameLayout, title: String, coverPath: String, quit: Runnable)
        /**
         * What the start is busy with: [stage] as MachlatorJni.nativeGetStartupProgress reports it (0 starting, 1/2/5/6
         * shaders and pipelines, 3 loading, 4 the game starts) and [text] to show.
         */
        fun progress(stage: Int, text: String)
        /** The game showed its first frame: the launch screen goes. */
        fun firstFrame()
        /** The way out has begun: the exit screen until the process ends. */
        fun closing()
    }

    @JvmStatic
    @Volatile
    var gameScreen: GameScreen? = null
}
