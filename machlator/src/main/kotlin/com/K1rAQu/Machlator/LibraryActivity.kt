package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.content.Intent
import android.graphics.Outline
import android.net.Uri
import android.os.Build
import android.os.Bundle
import android.os.Environment
import android.provider.DocumentsContract
import android.provider.Settings
import android.view.Gravity
import android.view.View
import android.view.ViewOutlineProvider
import android.view.WindowInsets
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * The launcher's main window, three destinations on a bottom bar:
 *
 *  - Games: the library. "+" opens the system folder picker; the chosen folder is searched for macOS .app bundles
 *    ([MacBundles.scan]) and each one found becomes a card with the name, icon and version read from the bundle. A
 *    tap opens the game's own screen (MainActivity: start, and every setting of that game).
 *  - Components: what all games share and the player installs: Vulkan drivers, Lossless.dll.
 *  - Settings: the launcher's own settings (language, file access, about).
 *
 * The first start shows a welcome page that asks for all-files access (games are read through ordinary file paths:
 * the runtime opens them with open(2)). The picker returns a document tree URI, which is turned into a path; a
 * provider whose folders have no path (cloud storage) cannot hold a game.
 */
class LibraryActivity : Activity() {
    companion object {
        /** Which destination to show: [TAB_GAMES], [TAB_STORE], [TAB_COMPONENTS] or [TAB_SETTINGS]. */
        const val EXTRA_TAB = "tab"
        /** Set by the download's notification: the window of downloads is opened. */
        const val EXTRA_DOWNLOADS = "downloads"
        /** Set by a Steam game's page: the add-ons and language window of that app id is opened (with [TAB_STORE]). */
        const val EXTRA_STEAM_PARTS = "steam_parts"
        /** Bannerlator: opened from its "+" (Add a game, Mac game): the add-a-game choice opens at once. */
        const val EXTRA_ADD_GAME = "bl_add_game"
        const val TAB_GAMES = 0
        const val TAB_STORE = 1
        const val TAB_COMPONENTS = 2
        const val TAB_SETTINGS = 3

        private const val REQ_MANAGE_STORAGE = 2001
        private const val REQ_PICK_TREE = 2002
        private const val REQ_PICK_DRIVER = 2003
        private const val REQ_PICK_LSFG = 2004
        private const val REQ_PICK_DMG = 2005
        private const val REQ_PICK_INSTALL_DIR = 2006
        private const val REQ_EXPORT_LAUNCHER_LOG = 2007
        /** How often the removable drives that hold games are looked at while the library is on screen (driveWatch). */
        private const val DRIVE_WATCH_MS = 2500L
        private const val KEY_LIBRARY_LIST = "library_list"
        private const val KEY_WELCOME_DONE = "welcome_done"
        /** The project's home: source code, releases, bug reports (the About card links to it). */
        private const val PROJECT_URL = "https://github.com/K1rAQu/Machlator"
    }

    private lateinit var ui: UiKit
    private lateinit var dmgUi: DmgInstallUi
    /** The launcher's own log in the Settings page: shared, saved or copied from there. */
    private lateinit var launcherLog: LauncherLogUi
    /** Folders of the games roots holding a game the library does not list; looked for on each return. */
    private var leftovers: List<GameRemoval.Leftover> = emptyList()
    /** Who asked for a folder through the system picker (an installation, or the default-folder setting). */
    private var pendingFolderPick: ((File) -> Unit)? = null

    private fun pickInstallFolder(onPicked: (File) -> Unit) {
        pendingFolderPick = onPicked
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_PICK_INSTALL_DIR)
    }
    private val pages = ArrayList<View>()
    private lateinit var markTab: (Int) -> Unit
    private var tab = TAB_GAMES

    private lateinit var gamesTitle: LinearLayout
    private lateinit var gamesBody: LinearLayout
    private lateinit var storeBody: LinearLayout
    private lateinit var storeTab: StoreTab
    private lateinit var downloads: DownloadsButton
    private lateinit var componentsBody: LinearLayout
    private lateinit var settingsBody: LinearLayout
    private lateinit var welcome: View
    private var games: List<GameEntry> = emptyList()
    private var refreshGen = 0

    private fun dp(v: Int): Int = (v * resources.displayMetrics.density).toInt()
    private fun prefs() = getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)
    private fun hasAccess(): Boolean = Environment.isExternalStorageManager()

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        StoreLog.init(this)
        L10n.load(this)
        // Steam signs in with the app (unless switched off in the Steam settings): only on a fresh start of the screen.
        if (savedInstanceState == null) SteamHost.startWithApp(this)
        ui = UiKit(this, oncePerPress = true)
        launcherLog = LauncherLogUi(this, ui) { name ->
            startActivityForResult(Intent(Intent.ACTION_CREATE_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "text/plain"
                putExtra(Intent.EXTRA_TITLE, name)
            }, REQ_EXPORT_LAUNCHER_LOG)
        }
        dmgUi = DmgInstallUi(this, ui, pickFolder = { onPicked -> pickInstallFolder(onPicked) }) {
            games = GameLibrary.load(this)
            showGames()
        }
        ui.fullScreen(window)
        ui.fadeBetweenScreens(this)

        // Portrait: pages over a bar of destinations. Landscape: a rail of destinations at the left, pages beside it.
        val wide = ui.landscape
        val root = LinearLayout(this).apply {
            orientation = if (wide) LinearLayout.HORIZONTAL else LinearLayout.VERTICAL
            setBackgroundColor(Ui.BG)
        }
        val pageHost = FrameLayout(this)
        gamesBody = pageColumn()
        storeBody = pageColumn()
        componentsBody = pageColumn()
        settingsBody = pageColumn()
        // EXPERIMENTAL (branch experimental/steam): the Store tab.
        storeTab = StoreTab(this, ui, storeBody, pickFolder = { onPicked -> pickInstallFolder(onPicked) }, openDownloads = { downloads.open() })
        for (body in listOf(gamesBody, storeBody, componentsBody, settingsBody)) {
            val scroll = ScrollView(this).apply {
                isFillViewport = true
                isVerticalScrollBarEnabled = false
                addView(body)
            }
            pages += scroll
            pageHost.addView(scroll, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT))
        }
        val (nav, mark) = ui.bottomNav(listOf(
            Icon.GAMES to tr("Games", "Игры", "Ігри"),
            Icon.STORE to tr("Store", "Магазины", "Магазини"),
            Icon.COMPONENTS to tr("Components", "Компоненты", "Компоненти"),
            Icon.SETTINGS to tr("Settings", "Настройки", "Налаштування"),
        ), vertical = wide) { selectTab(it) }
        markTab = mark
        if (wide) {
            nav.setPadding(0, dp(8), 0, 0)
            root.addView(nav, LinearLayout.LayoutParams(ui.railWidth, LinearLayout.LayoutParams.MATCH_PARENT))
            root.addView(pageHost, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.MATCH_PARENT, 1f))
        } else {
            root.addView(pageHost, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f))
            root.addView(nav)
        }

        welcome = buildWelcome()
        val frame = FrameLayout(this)
        rootFrame = frame
        frame.addView(root)
        // EXPERIMENTAL (branch experimental/steam): the downloads button floats over every tab, clear of the bar of destinations.
        downloads = DownloadsButton(this, ui) { storeTab.render() }
        downloads.onJobs = { if (!isFinishing && !isDestroyed) refreshPending() }
        frame.addView(downloads.view, FrameLayout.LayoutParams(downloads.size, downloads.size, Gravity.TOP or Gravity.START))
        frame.addView(welcome)
        val splash = LaunchSplash.attachIfNeeded(this, frame, savedInstanceState, wide)
        frame.setOnApplyWindowInsetsListener { _, insets ->
            // The status bar is hidden and the screen runs under the camera cut-out: only the navigation bar is kept clear.
            val bars = insets.getInsets(WindowInsets.Type.navigationBars())
            sideInsets = bars.left + bars.right
            root.setPadding(bars.left, 0, bars.right, 0)
            if (wide) pageHost.setPadding(0, 0, 0, bars.bottom) else nav.setPadding(dp(8), 0, dp(8), bars.bottom)
            welcome.setPadding(bars.left + dp(28), bars.top + dp(24), bars.right + dp(28), bars.bottom + dp(24))
            splash?.applyBarInsets(bars.left, bars.top, bars.right, bars.bottom)
            // The downloads button may sit anywhere along the side edges that is clear of the camera cut-out, the
            // navigation bar, the rail of destinations (landscape) and the bar of destinations (portrait).
            val cut = insets.getInsets(WindowInsets.Type.displayCutout())
            frame.post {
                downloads.setRoom(maxOf(bars.left, cut.left) + (if (wide) ui.railWidth else 0), maxOf(bars.top, cut.top) + dp(8),
                    frame.width - maxOf(bars.right, cut.right), frame.height - bars.bottom - (if (wide) dp(8) else dp(92)))
            }
            insets
        }
        setContentView(frame)
        selectTab(intent.getIntExtra(EXTRA_TAB, savedInstanceState?.getInt(EXTRA_TAB) ?: TAB_GAMES))
        // Bannerlator: "+" → Mac game lands here with the add-a-game choice open.
        if (savedInstanceState == null && intent.getBooleanExtra(EXTRA_ADD_GAME, false)) frame.post { if (!isFinishing) addGame() }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent.hasExtra(EXTRA_TAB)) selectTab(intent.getIntExtra(EXTRA_TAB, TAB_GAMES))
    }

    private fun gameRunning(): Boolean = runCatching {
        (getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager).runningAppProcesses.orEmpty().any { it.processName.endsWith(":game") }
    }.getOrDefault(false)

    override fun onSaveInstanceState(outState: Bundle) {
        super.onSaveInstanceState(outState)
        outState.putInt(EXTRA_TAB, tab)
    }

    override fun onDestroy() {
        // Until 2026-12-09 the store sign-in WebViews outlived the window (Activity and renderer leaked).
        if (::storeTab.isInitialized) storeTab.destroy()
        super.onDestroy()
    }

    /** The whole window: the picture of a start is laid over all of it ([showLaunchSplash]). */
    private lateinit var rootFrame: FrameLayout
    private var launchSplash: View? = null

    /**
     * "Play" was pressed: the picture of the start (the game's icon and name, "Starting": the same view the game
     * screen opens with) over the whole window at once, then [start]. The game's page that carries the start takes
     * most of a second to build on this thread, and its process another: up to 0.2.92 the library stood frozen and
     * then an empty screen showed for a couple of seconds (user, 2026-12-10). The picture is drawn before [start]
     * runs (two frames), and goes when another screen covers this one, or on the way back.
     */
    private fun showLaunchSplash(e: GameEntry, start: () -> Unit) {
        hideLaunchSplash()
        val v = LoadingView(this, e.name, GameLibrary.iconFile(this, e.id)).apply {
            starting()
            translationZ = dp(64).toFloat()  // above the floating downloads button
        }
        rootFrame.addView(v, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        launchSplash = v
        val frames = android.view.Choreographer.getInstance()
        frames.postFrameCallback { frames.postFrameCallback { if (!isFinishing && !isDestroyed) start() } }
    }

    private fun hideLaunchSplash() {
        launchSplash?.let { rootFrame.removeView(it) }
        launchSplash = null
    }

    override fun onStop() {
        super.onStop()
        hideLaunchSplash()
    }

    /** Which of the removable drives that hold games are there, as last seen by [driveWatch]; null = not looked yet. */
    private var drivesSeen: String? = null

    /**
     * A USB drive or a memory card with games on it, plugged in or taken out while the library is on screen: the tiles
     * follow within a few seconds (up to 0.3.49 only on the next return to this screen, so a drive plugged in with the
     * library open went on showing "folder not found"). The system's own word about it does not reach an app for a
     * USB drive it does not show to apps, so the drives' folders are looked at, off the UI thread, and only when some
     * game is on such a drive.
     */
    private val driveWatch = object : Runnable {
        override fun run() {
            val roots = games.filter { !it.isNet && StoragePaths.removable(it.appDir) }.mapNotNull { StoragePaths.volumeRoot(it.appDir) }.distinct()
            if (roots.isNotEmpty()) Thread({
                val now = roots.joinToString("|") { "$it:${File(it).list() != null}" }
                runOnUiThread {
                    if (isFinishing || isDestroyed) return@runOnUiThread
                    val before = drivesSeen
                    drivesSeen = now
                    if (before != null && before != now) {
                        showGames()
                        lookForLeftovers()
                    }
                }
            }, "mlr-drive-watch").start()
            rootFrame.postDelayed(this, DRIVE_WATCH_MS)
        }
    }

    override fun onPause() {
        super.onPause()
        rootFrame.removeCallbacks(driveWatch)
        DmgInstallJob.listener = null
        GameRemoval.listener = null
        storeTab.detach()
        downloads.detach()
        StoreJob.onLibraryChanged = null
        AppUpdate.onChange = null
    }

    /** An installation from a disk image changed (several times a second while a game is unpacked): its card among the games. */
    private fun refreshDmg() {
        dmgUi.settle()
        refreshPending()
    }

    /**
     * Deletions at work show on their games' cards (refreshPending); when one ended, its notice, and the list and the
     * leftovers looked at again.
     */
    private var removalsShown = 0
    private fun refreshRemoveCard() {
        val n = GameRemoval.jobs.size
        if (n < removalsShown) {
            removalsShown = n
            GameRemoval.notice?.let { Toast.makeText(this, it, Toast.LENGTH_LONG).show(); GameRemoval.notice = null }
            libraryChanged()
            return
        }
        removalsShown = n
        refreshPending()
    }

    // ---------------------------------------------------------------- installs and deletions on the cards

    /**
     * A game being installed from a store or deleted, drawn as a card among the games: [remove] tints it red, an
     * installation is greyed out; both carry a bar. [job]: the store download behind an installation.
     */
    private class Pending(
        val key: String, val name: String, val remove: Boolean, val icon: android.graphics.Bitmap?,
        val job: StoreJob.Job?, val removal: GameRemoval.Job?,
        /** A cancelled download whose files are being deleted. */
        val cleanup: StoreJob.Cleanup? = null,
        /** An installation from a disk image. */
        val dmg: DmgInstallUi.Item? = null,
    )

    /** The bar and the status line of each pending card shown, by key: moved in place between rebuilds. */
    private class PendingViews(val bar: ProgressLine, val status: TextView)
    private val pendingViews = HashMap<String, PendingViews>()
    private var pendingShown = ""

    private fun pendingItems(): List<Pending> {
        val out = ArrayList<Pending>()
        for (j in GameRemoval.jobs.values) out += Pending("rm:" + j.path, j.name, true, j.icon, null, j)
        val dirs = games.map { it.appDir }
        for (j in StoreJob.jobs) {
            // A record of a download whose folder holds a game of the library: the game's own card stands for it.
            if (StoreDownload.holdsInstalled(j.dest, dirs)) continue
            // A cancelled download turns red at once, like a deletion: that is what it is from this moment on.
            out += Pending("dl:${j.store}_${j.id}", j.name, j.discarding, null, j, null)
        }
        for (c in StoreJob.cleanups) out += Pending("clean:" + c.key, c.name, true, null, null, null, c)
        dmgUi.item()?.let { out += Pending(it.key, it.name, it.removing, null, null, null, null, it) }
        return out
    }

    /** What decides the cards' layout: which pending items there are and in which state. */
    private fun pendingSignature(items: List<Pending>): String =
        items.joinToString("|") { it.key + ":" + (it.job?.let { j -> "${j.state}:${j.stopping}:${j.discarding}" } ?: it.dmg?.let { d -> dmgUi.signature(d) } ?: "") }

    private fun pendingStatus(p: Pending): String {
        p.removal?.let { j ->
            val pct = (j.share * 100).toInt()
            return tr("Deleting · ", "Удаление · ", "Видалення · ") +
                if (j.total > 0) "${sizeText(j.done)} / ${sizeText(j.total)} · $pct%" else "$pct%"
        }
        p.dmg?.let { return dmgUi.status(it) }
        p.cleanup?.let { c ->
            return tr("Deleting the downloaded files", "Удаление загруженных файлов", "Видалення завантажених файлів") +
                if (c.total > 0) " · ${(c.share * 100).toInt()}%" else "…"
        }
        return p.job?.let { downloads.shortStatus(it) } ?: ""
    }

    private fun pendingShare(p: Pending): Float = p.removal?.share ?: p.cleanup?.share ?: p.dmg?.let { dmgUi.share(it) } ?: p.job?.share ?: 0f

    /** Cards came or went (or changed state): the list again; otherwise only the bars and the lines move. */
    private fun refreshPending() {
        if (!::downloads.isInitialized) return
        val items = pendingItems()
        if (pendingSignature(items) != pendingShown) {
            showGames()
            return
        }
        for (p in items) {
            val v = pendingViews[p.key] ?: continue
            v.bar.share = pendingShare(p)
            v.bar.invalidate()
            val s = pendingStatus(p)
            if (v.status.text != s) v.status.text = s
        }
    }

    /** A thin rounded bar: [share] of it in [color] over a quiet track. */
    private inner class ProgressLine(private val color: Int) : View(this@LibraryActivity) {
        var share = 0f
        private val paint = android.graphics.Paint(android.graphics.Paint.ANTI_ALIAS_FLAG)
        private val rect = android.graphics.RectF()
        override fun onDraw(canvas: android.graphics.Canvas) {
            val r = height / 2f
            paint.color = Ui.alpha(color, 0x33)
            rect.set(0f, 0f, width.toFloat(), height.toFloat())
            canvas.drawRoundRect(rect, r, r, paint)
            val w = width * share.coerceIn(0f, 1f)
            if (w > 0f) {
                paint.color = color
                rect.set(0f, 0f, maxOf(w, height.toFloat()), height.toFloat())
                canvas.drawRoundRect(rect, r, r, paint)
            }
        }
    }

    /** The picture of a pending card: the game's icon, the store's picture or the first letter, tinted for its state. */
    private fun pendingArt(p: Pending, radius: Float, small: Boolean): View = SquareFrame(this).apply {
        background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, radius)
        roundClip(this, radius)
        val lp = FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)
        val urls = p.job?.let { downloads.artUrls(it) }.orEmpty()
        val picture: View = when {
            p.icon != null -> ImageView(this@LibraryActivity).apply {
                setImageBitmap(p.icon)
                scaleType = ImageView.ScaleType.FIT_CENTER
                val pad = if (small) dp(4) else dp(10)
                setPadding(pad, pad, pad, pad)
            }
            urls.isNotEmpty() -> StoreArt.view(this@LibraryActivity, p.key.removePrefix("dl:"), urls, dp(40), dp(40), radius)
            else -> TextView(this@LibraryActivity).apply {
                text = p.name.trim().take(1).uppercase()
                setTextColor(if (p.remove) Ui.DANGER else Ui.MUTED)
                textSize = if (small) 22f else 46f
                typeface = Ui.BOLD
                gravity = Gravity.CENTER
            }
        }
        if (!p.remove) {
            // Installing: the picture greyed out until the game is there.
            (picture as? ImageView)?.colorFilter = android.graphics.ColorMatrixColorFilter(
                android.graphics.ColorMatrix().apply { setSaturation(0f) })
            picture.alpha = 0.45f
        }
        addView(picture, lp)
        if (p.remove) addView(View(this@LibraryActivity).apply { setBackgroundColor(Ui.alpha(Ui.DANGER, 0x38)) }, lp)
    }

    /** The round button of a pending installation's card: cancel (asks first). Deletions cannot be stopped halfway. */
    private fun pendingCancel(p: Pending): View? {
        p.dmg?.let { d ->
            if (d.removing) return null
            return ui.iconButton(Icon.CLOSE, Ui.TEXT) { dmgUi.cancel(d) }.apply {
                background = RoundDrawable(Ui.alpha(Ui.BG, 0xCC), Ui.LINE, dp(1).toFloat(), dp(22).toFloat())
                contentDescription = tr("Cancel the installation", "Отменить установку", "Скасувати встановлення")
            }
        }
        val job = p.job ?: return null
        if (job.discarding) return null  // cancelled already
        return ui.iconButton(Icon.CLOSE, Ui.TEXT) { downloads.cancel(job) }.apply {
            background = RoundDrawable(Ui.alpha(Ui.BG, 0xCC), Ui.LINE, dp(1).toFloat(), dp(22).toFloat())
            contentDescription = tr("Cancel the installation", "Отменить установку", "Скасувати встановлення")
        }
    }

    private fun pendingStatusView(p: Pending, color: Int): TextView = TextView(this).apply {
        text = pendingStatus(p)
        setTextColor(color)
        textSize = 12f
        typeface = Ui.MEDIUM
        maxLines = 1
        ellipsize = android.text.TextUtils.TruncateAt.END
    }

    private fun pendingTapped(p: Pending) {
        p.dmg?.let { dmgUi.tapped(it); return }
        val job = p.job
        if (job == null) {
            Toast.makeText(this, tr("${p.name} is being deleted.", "${p.name} удаляется.", "${p.name} видаляється."), Toast.LENGTH_SHORT).show()
            return
        }
        downloads.toggle(job)
    }

    private fun pendingCard(p: Pending): View {
        val accent = if (p.remove) Ui.DANGER else Ui.ACCENT
        val bar = ProgressLine(accent).apply { share = pendingShare(p) }
        val status = pendingStatusView(p, if (p.remove) Ui.DANGER else Ui.MUTED)
        pendingViews[p.key] = PendingViews(bar, status)
        return LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = if (p.remove) RoundDrawable(Ui.DANGER_SOFT, Ui.alpha(Ui.DANGER, 0x80), dp(1).toFloat(), dp(24).toFloat())
            else RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), dp(24).toFloat())
            if (ui.landscape) setPadding(dp(8), dp(8), dp(8), dp(10)) else setPadding(dp(10), dp(10), dp(10), dp(14))
            addView(pendingArt(p, dp(16).toFloat(), small = false).also { art ->
                pendingCancel(p)?.let { (art as FrameLayout).addView(it, FrameLayout.LayoutParams(dp(44), dp(44),
                    Gravity.BOTTOM or Gravity.END).apply { setMargins(0, 0, dp(8), dp(8)) }) }
            }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
            addView(TextView(this@LibraryActivity).apply {
                text = p.name
                setTextColor(if (p.remove) Ui.TEXT else Ui.MUTED)
                textSize = 15.5f
                typeface = Ui.MEDIUM
                maxLines = if (ui.landscape) 1 else 2
                minLines = if (ui.landscape) 1 else 2
                ellipsize = android.text.TextUtils.TruncateAt.END
                setLineSpacing(0f, 1.05f)
                setPadding(dp(4), if (ui.landscape) dp(8) else dp(12), dp(4), 0)
            })
            addView(status.apply { setPadding(dp(4), dp(3), dp(4), 0) })
            addView(bar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(6)).apply {
                topMargin = if (ui.landscape) dp(6) else dp(10)
                leftMargin = dp(4); rightMargin = dp(4)
            })
            ui.tappable(this, 24f, if (p.remove) Ui.DANGER else Ui.TEXT)
            setOnClickListener { pendingTapped(p) }
            if (p.job != null) setOnLongClickListener { downloads.open(); true }
        }
    }

    private fun pendingRow(p: Pending): View {
        val accent = if (p.remove) Ui.DANGER else Ui.ACCENT
        val bar = ProgressLine(accent).apply { share = pendingShare(p) }
        val status = pendingStatusView(p, if (p.remove) Ui.DANGER else Ui.MUTED)
        pendingViews[p.key] = PendingViews(bar, status)
        return LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = if (p.remove) RoundDrawable(Ui.DANGER_SOFT, Ui.alpha(Ui.DANGER, 0x80), dp(1).toFloat(), dp(20).toFloat())
            else RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), dp(20).toFloat())
            setPadding(dp(10), dp(10), dp(14), dp(10))
            addView(pendingArt(p, dp(13).toFloat(), small = true), LinearLayout.LayoutParams(dp(54), LinearLayout.LayoutParams.WRAP_CONTENT))
            addView(LinearLayout(this@LibraryActivity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), 0, 0, 0)
                addView(TextView(this@LibraryActivity).apply {
                    text = p.name
                    setTextColor(if (p.remove) Ui.TEXT else Ui.MUTED)
                    textSize = 15.5f
                    typeface = Ui.MEDIUM
                    maxLines = 1
                    ellipsize = android.text.TextUtils.TruncateAt.END
                })
                addView(status.apply { setPadding(0, dp(2), 0, 0) })
                addView(bar, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, dp(5)).apply { topMargin = dp(8) })
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            pendingCancel(p)?.let { addView(it, LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) }) }
            ui.tappable(this, 20f, if (p.remove) Ui.DANGER else Ui.TEXT)
            setOnClickListener { pendingTapped(p) }
            if (p.job != null) setOnLongClickListener { downloads.open(); true }
        }
    }

    /** The library changed here (removed, added, deleted): the list again now, the leftovers again off the UI thread. */
    private fun libraryChanged() {
        games = GameLibrary.load(this)
        showGames()
        lookForLeftovers()
    }

    private fun lookForLeftovers() {
        if (!hasAccess()) return
        val gen = ++leftoverGen
        Thread {
            val found = runCatching { GameRemoval.leftovers(applicationContext) }.getOrDefault(emptyList())
            runOnUiThread {
                if (!isFinishing && !isDestroyed && gen == leftoverGen) {
                    val changed = found.map { it.dir.path } != leftovers.map { it.dir.path } ||
                        found.map { it.size.bytes } != leftovers.map { it.size.bytes }
                    leftovers = found
                    if (changed) showGames()
                }
            }
        }.start()
    }
    private var leftoverGen = 0

    override fun onResume() {
        super.onResume()
        hideLaunchSplash()
        DmgInstallJob.listener = { runOnUiThread { if (!isFinishing && !isDestroyed) refreshDmg() } }
        dmgUi.settle()
        GameRemoval.listener = { runOnUiThread { if (!isFinishing && !isDestroyed) refreshRemoveCard() } }
        welcome.visibility = if (!hasAccess() && !prefs().getBoolean(KEY_WELCOME_DONE, false)) View.VISIBLE else View.GONE
        games = GameLibrary.load(this)
        drivesSeen = null
        rootFrame.removeCallbacks(driveWatch)
        rootFrame.postDelayed(driveWatch, DRIVE_WATCH_MS)
        showGames()
        // The other pages are filled again when they are next looked at, not on every return to this screen: up to
        // 0.3.49 all three were rebuilt here (drivers listed, free room asked, dozens of views made) in the very
        // frames of the way back from a game's page, which stuttered (user, 2026-12-13).
        componentsStale = true
        settingsStale = true
        freshen(tab)
        AppUpdate.onChange = { runOnUiThread { if (!isFinishing && !isDestroyed) showUpdate() } }
        downloads.attach()
        storeTab.attach()
        intent.getIntExtra(EXTRA_STEAM_PARTS, 0).let { appId ->
            if (appId > 0) {
                intent.removeExtra(EXTRA_STEAM_PARTS)
                storeTab.openParts(appId)
            }
        }
        // Downloads that made way for a game go on now that the player is back and the game is gone.
        if (!gameRunning()) StoreJob.resumeAfterGame(this)
        if (intent.getBooleanExtra(EXTRA_DOWNLOADS, false)) {
            intent.removeExtra(EXTRA_DOWNLOADS)
            downloads.open()
        }
        StoreJob.onLibraryChanged = {
            runOnUiThread {
                if (!isFinishing && !isDestroyed) {
                    games = GameLibrary.load(this)
                    showGames()
                }
            }
        }
        // Off the UI thread: the first start after an update carries the single-game installation over, and every
        // return looks at the games' folders again (a changed bundle is read again, which scans its executable).
        val gen = ++refreshGen
        Thread {
            GameLibrary.migrateLegacy(applicationContext)
            val fresh = GameLibrary.refresh(applicationContext)
            runOnUiThread {
                if (!isFinishing && !isDestroyed && gen == refreshGen) {
                    games = fresh
                    showGames()
                    lookForLeftovers()
                }
            }
        }.start()
    }

    /** A page has been shown: from then on a change of tab brings its page in with a short animation (UiKit.showPage). */
    private var tabShown = false

    /** The Components / Settings page shows what was true when it was last filled: it is filled again when next shown. */
    private var componentsStale = true
    private var settingsStale = true

    /** Fills the page of tab [index] again when what it shows may be out of date ([onResume] marks both so). */
    private fun freshen(index: Int) {
        if (index == TAB_COMPONENTS && componentsStale) showComponents()
        if (index == TAB_SETTINGS && settingsStale) showSettings()
    }

    private fun selectTab(index: Int) {
        val to = index.coerceIn(0, pages.size - 1)
        val changed = to != tab
        tab = to
        freshen(tab)
        ui.showPage(pages, pages[tab], animate = tabShown && changed)
        tabShown = true
        markTab(tab)
        if (tab == TAB_SETTINGS) AppUpdate.checkIfStale(this)
    }

    private fun pageColumn(): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.VERTICAL
        if (ui.landscape) setPadding(dp(20), dp(12), dp(20), dp(16)) else setPadding(dp(20), dp(20), dp(20), dp(28))
    }

    /** Left and right system insets (a display cut-out in landscape), known after the first layout pass. */
    private var sideInsets = 0

    /** Width a page's content has, in pixels: the screen without the rail, the insets and the page's padding. */
    private fun contentWidth(): Int =
        resources.displayMetrics.widthPixels - sideInsets - (if (ui.landscape) ui.railWidth else 0) - dp(40)

    /** Lays [items] out in rows of [columns] equal cells with a gap between them. */
    private fun <T> addGrid(col: LinearLayout, items: List<T>, columns: Int, gap: Int, cell: (T) -> View) {
        for (rowItems in items.chunked(columns)) {
            val row = LinearLayout(this).apply { orientation = LinearLayout.HORIZONTAL }
            for (i in 0 until columns) {
                val e = rowItems.getOrNull(i)
                // An empty cell keeps the column width; height 1 (a plain View asked to wrap takes all the room there is).
                val lp = LinearLayout.LayoutParams(0, if (e != null) LinearLayout.LayoutParams.WRAP_CONTENT else 1, 1f).apply {
                    if (i > 0) leftMargin = dp(gap)
                    bottomMargin = dp(gap)
                }
                row.addView(if (e != null) cell(e) else View(this), lp)
            }
            col.addView(row)
        }
    }

    private fun requestAccess() {
        startActivityForResult(
            Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:$packageName")),
            REQ_MANAGE_STORAGE,
        )
    }

    private fun spacer(height: Int): View = View(this).apply {
        layoutParams = LinearLayout.LayoutParams(1, dp(height))
    }

    // ---------------------------------------------------------------- welcome (first start)

    /**
     * The page scrolls and, in landscape, stands in two columns: what Machlator is on the left, the file access request
     * and its buttons on the right. As one column that does not scroll, a landscape handheld (AYN Odin 3, 1080 px tall)
     * showed the art, the name and the three lines and left "Grant file access" and "Not now" below the screen: the
     * player had to turn the device to portrait to go on.
     */
    private fun buildWelcome(): View {
        val wide = ui.landscape
        val col = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val ask = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val welcomeArt = LaunchSplash.art(this)
        if (welcomeArt != null) {
            val side = dp(if (wide) 84 else 120)
            col.addView(ImageView(this).apply {
                setImageBitmap(welcomeArt)
                scaleType = ImageView.ScaleType.FIT_CENTER
            }, LinearLayout.LayoutParams(side, side))
        } else {
            col.addView(TextView(this).apply {
                text = "M"
                setTextColor(Ui.ON_ACCENT)
                textSize = 34f
                typeface = Ui.BOLD
                gravity = Gravity.CENTER
                background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(22).toFloat())
            }, LinearLayout.LayoutParams(dp(72), dp(72)))
        }
        col.addView(TextView(this).apply {
            text = "Machlator"
            setTextColor(Ui.TEXT)
            textSize = 34f
            typeface = Ui.BOLD
            setPadding(0, dp(if (welcomeArt != null) 10 else 20), 0, 0)
        })
        col.addView(ui.body(tr("Mac games built for Apple Silicon, running on your phone without CPU emulation.",
            "Mac-игры для Apple Silicon на вашем телефоне, без эмуляции процессора.",
            "Mac-ігри для Apple Silicon на вашому телефоні, без емуляції процесора."), Ui.MUTED, 15f))
        col.addView(spacer(22))
        for ((icon, text) in listOf(
            Icon.FOLDER to tr("Point at a folder: the game, its name and icon are found for you",
                "Укажите папку — игра, её название и иконка найдутся сами",
                "Вкажіть папку — гра, її назва та іконка знайдуться самі"),
            Icon.COMPONENTS to tr("Drivers and other components in one place, shared by all games",
                "Драйверы и другие компоненты в одном месте, общие для всех игр",
                "Драйвери та інші компоненти в одному місці, спільні для всіх ігор"),
            Icon.SETTINGS to tr("Every game keeps its own settings and shader cache",
                "У каждой игры свои настройки и свой кэш шейдеров",
                "У кожної гри свої налаштування і свій кеш шейдерів"),
        )) {
            col.addView(LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(0, dp(9), 0, dp(9))
                addView(ImageView(this@LibraryActivity).apply {
                    setImageDrawable(IconDrawable(icon, Ui.ACCENT))
                    setPadding(dp(9), dp(9), dp(9), dp(9))
                    background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(14).toFloat())
                }, LinearLayout.LayoutParams(dp(42), dp(42)))
                addView(TextView(this@LibraryActivity).apply {
                    this.text = text
                    setTextColor(Ui.TEXT)
                    textSize = 14.5f
                    setLineSpacing(0f, 1.12f)
                    setPadding(dp(14), 0, 0, 0)
                }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            })
        }
        ask.addView(ui.body(tr("Machlator needs access to all files to read the games you add and to write logs next " +
            "to them. Game files are only read.",
            "Machlator нужен доступ ко всем файлам, чтобы читать добавленные игры и писать логи рядом с ними. " +
                "Файлы игр только читаются.",
            "Machlator потрібен доступ до всіх файлів, щоб читати додані ігри й писати логи поруч із ними. Файли ігор лише " +
            "читаються."), Ui.MUTED, 13f))
        ask.addView(ui.primary(tr("Grant file access", "Выдать доступ к файлам", "Надати доступ до файлів")) { requestAccess() }, ui.full(View(this), 16))
        ask.addView(TextView(this).apply {
            text = tr("Not now", "Позже", "Пізніше")
            setTextColor(Ui.MUTED)
            textSize = 14.5f
            typeface = Ui.MEDIUM
            gravity = Gravity.CENTER
            setPadding(0, dp(16), 0, dp(8))
            setOnClickListener {
                prefs().edit().putBoolean(KEY_WELCOME_DONE, true).apply()
                welcome.visibility = View.GONE
            }
        })
        val wrap = LinearLayout.LayoutParams.WRAP_CONTENT
        val page = LinearLayout(this)
        if (wide) {
            page.orientation = LinearLayout.HORIZONTAL
            page.gravity = Gravity.CENTER_VERTICAL
            page.addView(col, LinearLayout.LayoutParams(0, wrap, 1f))
            page.addView(View(this), LinearLayout.LayoutParams(dp(40), 1))
            page.addView(ask, LinearLayout.LayoutParams(0, wrap, 1f))
        } else {
            page.orientation = LinearLayout.VERTICAL
            page.addView(View(this), LinearLayout.LayoutParams(1, 0, 1f))
            page.addView(col, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, wrap))
            page.addView(View(this), LinearLayout.LayoutParams(1, 0, 1.4f))
            page.addView(ask, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, wrap))
        }
        // fillViewport: a page shorter than the screen still fills it (the spacers above share what is left), a taller
        // one scrolls. The insets listener pads this view.
        return ScrollView(this).apply {
            isFillViewport = true
            setBackgroundColor(Ui.BG)
            isClickable = true  // nothing under the page reacts to touches
            addView(page, FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, wrap))
        }
    }

    // ---------------------------------------------------------------- games

    private fun verdictText(e: GameEntry): Pair<String, Int> = when (e.verdict()) {
        GameEntry.Verdict.SUPPORTED -> tr("Supported", "Поддерживается", "Підтримується") to Ui.OK
        GameEntry.Verdict.TRY -> tr("Experimental", "Экспериментально", "Експериментально") to Ui.WARN
        GameEntry.Verdict.BROKEN -> tr("Will not run", "Не запустится", "Не запуститься") to Ui.DANGER
        // A game on a USB drive or a memory card that is not plugged in is not lost: it is back with the drive.
        GameEntry.Verdict.MISSING -> if (driveAway(e)) tr("Drive not connected", "Накопитель не подключён", "Накопичувач не підключено") to Ui.WARN
            else tr("Folder not found", "Папка не найдена", "Папку не знайдено") to Ui.DANGER
    }

    /** The game lies on a drive that can be taken out and is not there now (a USB drive, a memory card). */
    private fun driveAway(e: GameEntry): Boolean = !e.isNet && StoragePaths.missingVolume(e.appDir) != null

    private fun verdictLong(e: GameEntry): String = when (e.verdict()) {
        GameEntry.Verdict.SUPPORTED -> tr("Supported: the game was checked and plays on a phone",
            "Поддерживается: игра проверена и играется на телефоне",
            "Підтримується: гру перевірено, і в неї грають на телефоні") +
            (if (GameLibrary.isNativeGpu(e)) tr(". CPU + GPU native: its Vulkan goes straight to the phone's driver, with no Metal in between",
                ". CPU + GPU нативно: её Vulkan идёт прямо в драйвер телефона, без Metal посередине",
                ". CPU + GPU нативно: її Vulkan іде прямо в драйвер телефона, без Metal посередині") else "")
        GameEntry.Verdict.TRY -> tr("Experimental: the game is not checked yet, it may not start or show errors",
            "Экспериментально: игра ещё не проверена, она может не запуститься или работать с ошибками",
            "Експериментально: гру ще не перевірено, вона може не запуститися або працювати з помилками")
        GameEntry.Verdict.BROKEN -> tr("Will not run", "Не запустится", "Не запуститься")
        GameEntry.Verdict.MISSING -> if (driveAway(e)) tr("The drive with this game is not connected: plug it in and the game is back",
            "Накопитель с этой игрой не подключён: подключите его, и игра вернётся",
            "Накопичувач із цією грою не підключено: підключіть його, і гра повернеться")
            else tr("The game's folder is not there", "Папки игры нет на месте", "Папки гри немає на місці")
    }

    private fun showGames() {
        val col = gamesBody
        col.removeAllViews()
        val count = games.size
        val head = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val subtitle = when {
            count == 0 -> tr("Mac games for Apple Silicon", "Mac-игры для Apple Silicon", "Mac-ігри для Apple Silicon")
            else -> countText(count, "game", "games", "игра", "игры", "игр", "гра", "гри", "ігор")
        }
        val wide = ui.landscape
        val asList = prefs().getBoolean(KEY_LIBRARY_LIST, false)
        head.addView(ui.screenTitle(tr("Library", "Библиотека", "Бібліотека"), subtitle, compact = wide),
            LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
        if (count > 0) {
            // Cards or a list: the button shows the view a tap switches to.
            head.addView(ui.iconButton(if (asList) Icon.GAMES else Icon.LIST, Ui.TEXT) {
                prefs().edit().putBoolean(KEY_LIBRARY_LIST, !asList).apply()
                showGames()
            }.apply {
                contentDescription = if (asList) tr("Show as cards", "Показать карточками", "Показати картками") else tr("Show as a list", "Показать списком",
                    "Показати списком")
                (layoutParams as LinearLayout.LayoutParams).rightMargin = dp(10)
            })
            head.addView(ImageView(this).apply {
                setImageDrawable(IconDrawable(Icon.PLUS, Ui.ON_ACCENT))
                setPadding(dp(11), dp(11), dp(11), dp(11))
                background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(24).toFloat())
                contentDescription = tr("Add game", "Добавить игру", "Додати гру")
                ui.once(this) { addGame() }
            }, if (wide) LinearLayout.LayoutParams(dp(44), dp(44)) else LinearLayout.LayoutParams(dp(48), dp(48)))
        }
        col.addView(head)
        col.addView(spacer(if (wide) 10 else 18))
        // Installations (from a store, from a disk image) and deletions at work: cards of their own among the games (pendingCard).
        val pending = if (::downloads.isInitialized) pendingItems() else emptyList()
        pendingViews.clear()
        pendingShown = pendingSignature(pending)
        removalsShown = GameRemoval.jobs.size
        val removing = pending.mapNotNull { it.removal?.entryId }.toSet()

        if (!hasAccess()) {
            col.addView(LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                background = RoundDrawable(Ui.DANGER_SOFT, 0, 0f, dp(22).toFloat())
                setPadding(dp(18), dp(16), dp(18), dp(18))
                addView(TextView(this@LibraryActivity).apply {
                    text = tr("No access to files", "Нет доступа к файлам", "Немає доступу до файлів")
                    setTextColor(Ui.TEXT)
                    textSize = 16f
                    typeface = Ui.BOLD
                })
                addView(ui.body(tr("Without it Machlator cannot find games, read them or write logs.",
                    "Без него Machlator не может находить игры, читать их и писать логи.",
                    "Без нього Machlator не може знаходити ігри, читати їх і писати логи."), Ui.TEXT, 13f))
                addView(ui.primary(tr("Grant file access", "Выдать доступ к файлам", "Надати доступ до файлів"), Ui.DANGER) { requestAccess() },
                    ui.full(View(this@LibraryActivity), 14))
            }, ui.panelLp())
        }

        if (count == 0 && pending.isEmpty()) {
            col.addView(LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                gravity = Gravity.CENTER_HORIZONTAL
                background = RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), dp(26).toFloat())
                setPadding(dp(24), dp(34), dp(24), dp(24))
                addView(ImageView(this@LibraryActivity).apply {
                    setImageDrawable(IconDrawable(Icon.GAMES, Ui.ACCENT))
                    setPadding(dp(18), dp(18), dp(18), dp(18))
                    background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(36).toFloat())
                }, LinearLayout.LayoutParams(dp(72), dp(72)))
                addView(TextView(this@LibraryActivity).apply {
                    text = tr("Add your first game", "Добавьте первую игру", "Додайте першу гру")
                    setTextColor(Ui.TEXT)
                    textSize = 20f
                    typeface = Ui.BOLD
                    gravity = Gravity.CENTER
                    setPadding(0, dp(18), 0, 0)
                })
                addView(ui.body(tr("Choose the folder where a Mac game lies: the .app itself, the folder above it, or a " +
                    "folder with several games. Game files are only read.",
                    "Выберите папку, где лежит Mac-игра: саму .app, папку над ней или папку с несколькими играми. " +
                        "Файлы игры только читаются.",
                    "Виберіть папку, де лежить Mac-гра: саму .app, папку над нею або папку з кількома іграми. Файли гри " +
                    "лише читаються."), Ui.MUTED, 13.5f).apply { gravity = Gravity.CENTER })
                addView(ui.primary(tr("Add game", "Добавить игру", "Додати гру")) { addGame() }, ui.full(View(this@LibraryActivity), 22))
            })
            addLeftovers(col)
            return
        }

        // A game being deleted shows as its deletion's card, not as itself. A further program of a game (The Long
        // Dark's episodes beside the survival game) has no tile unless the player asked for it in the game's details.
        val parts = GameLibrary.hiddenParts(this, games)
        val sorted: List<Any> = (games.filter { it.id !in removing && it.id !in parts } + pending)
            .sortedBy { (if (it is GameEntry) it.name else (it as Pending).name).lowercase() }
        val widthDp = (contentWidth() / resources.displayMetrics.density).toInt()
        if (asList) {
            addGrid(col, sorted, if (wide) 2 else 1, 8) { if (it is GameEntry) gameRow(it) else pendingRow(it as Pending) }
        } else {
            // Two cards across on a phone held upright; on its side smaller ones (about 125 dp), as many as fit, so that
            // a whole row with its captions is in view.
            addGrid(col, sorted, if (wide) (widthDp / 125).coerceIn(3, 9) else (widthDp / 160).coerceIn(2, 4), 12) {
                if (it is GameEntry) gameCard(it) else pendingCard(it as Pending)
            }
        }
        col.addView(ui.body(tr("Hold a game for details or to remove it.",
            "Удерживайте игру, чтобы посмотреть сведения или удалить её.",
            "Утримуйте гру, щоб переглянути відомості або видалити її."), Ui.DIM, 12f).apply {
            gravity = Gravity.CENTER
            setPadding(0, dp(10), 0, 0)
        })
        addLeftovers(col)
    }

    /**
     * "Not in library": folders of the games roots that hold a game the library does not list (a game removed from the
     * library whose files stayed). Each can be added back or have its files deleted; nothing is deleted by itself.
     */
    private fun addLeftovers(col: LinearLayout) {
        if (leftovers.isEmpty()) return
        col.addView(TextView(this).apply {
            text = tr("Not in library", "Нет в библиотеке", "Немає в бібліотеці")
            setTextColor(Ui.TEXT)
            textSize = 17f
            typeface = Ui.BOLD
            setPadding(dp(4), dp(22), 0, 0)
        })
        col.addView(ui.body(tr("Games found in the games folder that are not in your library. Their files take room on the phone.",
            "Игры в папке игр, которых нет в библиотеке. Их файлы занимают место на телефоне.",
            "Ігри в папці ігор, яких немає в бібліотеці. Їхні файли займають місце на телефоні."), Ui.MUTED, 12.5f).apply {
            setPadding(dp(4), dp(2), 0, dp(10))
        })
        for (l in leftovers) {
            col.addView(LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                background = RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), dp(20).toFloat())
                setPadding(dp(16), dp(14), dp(16), dp(14))
                addView(TextView(this@LibraryActivity).apply {
                    text = l.name
                    setTextColor(Ui.TEXT)
                    textSize = 15.5f
                    typeface = Ui.MEDIUM
                    maxLines = 1
                    ellipsize = android.text.TextUtils.TruncateAt.END
                })
                addView(ui.body(sizeText(l.size.bytes) + " · " + l.dir.path, Ui.MUTED, 12f).apply {
                    setPadding(0, dp(2), 0, 0)
                })
                addView(LinearLayout(this@LibraryActivity).apply {
                    orientation = LinearLayout.HORIZONTAL
                    addView(ui.ghost(tr("Add to library", "Добавить в библиотеку", "Додати до бібліотеки")) {
                        for (b in l.bundles) GameLibrary.add(applicationContext, b, beside = l.bundles.map { it.appDir })
                        Toast.makeText(this@LibraryActivity, tr("${l.name} is back in the library.", "${l.name} снова в библиотеке.",
                            "${l.name} знову в бібліотеці."),
                            Toast.LENGTH_SHORT).show()
                        libraryChanged()
                    }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                    addView(ui.ghost(tr("Delete files", "Удалить файлы", "Видалити файли"), Ui.DANGER) {
                        RemoveDialog(this@LibraryActivity, ui) { libraryChanged() }.show(l)
                    }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply { leftMargin = dp(8) })
                }, ui.full(View(this@LibraryActivity), 10))
            }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)
                .apply { bottomMargin = dp(8) })
        }
    }

    /** A square whose height follows its width: the game's artwork. */
    private class SquareFrame(ctx: Context) : FrameLayout(ctx) {
        override fun onMeasure(widthMeasureSpec: Int, heightMeasureSpec: Int) = super.onMeasure(widthMeasureSpec, widthMeasureSpec)
    }

    private fun roundClip(v: View, radius: Float) {
        v.outlineProvider = object : ViewOutlineProvider() {
            override fun getOutline(view: View, outline: Outline) {
                outline.setRoundRect(0, 0, view.width, view.height, radius)
            }
        }
        v.clipToOutline = true
    }

    private fun gameCard(e: GameEntry): View {
        val (verdict, color) = verdictText(e)
        return LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), dp(24).toFloat())
            if (ui.landscape) setPadding(dp(8), dp(8), dp(8), dp(10)) else setPadding(dp(10), dp(10), dp(10), dp(14))
            addView(artwork(e, dp(16).toFloat()).also { art ->
                // Play: a round button in the artwork's corner, clear of the name (asks first: PlayConfirm).
                (art as? FrameLayout)?.addView(playButton(e), FrameLayout.LayoutParams(dp(44), dp(44),
                    Gravity.BOTTOM or Gravity.END).apply { setMargins(0, 0, dp(8), dp(8)) })
            }, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
            addView(TextView(this@LibraryActivity).apply {
                text = e.name
                setTextColor(Ui.TEXT)
                textSize = 15.5f
                typeface = Ui.MEDIUM
                maxLines = if (ui.landscape) 1 else 2
                minLines = if (ui.landscape) 1 else 2
                ellipsize = android.text.TextUtils.TruncateAt.END
                setLineSpacing(0f, 1.05f)
                setPadding(dp(4), if (ui.landscape) dp(8) else dp(12), dp(4), 0)
            })
            addView(TextView(this@LibraryActivity).apply {
                text = GameLibrary.about(e, store = false)
                setTextColor(Ui.MUTED)
                textSize = 12f
                maxLines = 1
                ellipsize = android.text.TextUtils.TruncateAt.END
                setPadding(dp(4), dp(3), dp(4), 0)
            })
            addView(LinearLayout(this@LibraryActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                setPadding(dp(4), if (ui.landscape) dp(5) else dp(9), dp(4), 0)
                addView(View(this@LibraryActivity).apply { background = RoundDrawable(color, 0, 0f, dp(4).toFloat()) },
                    LinearLayout.LayoutParams(dp(8), dp(8)))
                addView(TextView(this@LibraryActivity).apply {
                    text = verdict + if (e.updated) tr(" · updated", " · обновлена", " · оновлено") else ""
                    setTextColor(color)
                    textSize = 12f
                    typeface = Ui.MEDIUM
                    maxLines = 1
                    ellipsize = android.text.TextUtils.TruncateAt.END
                    setPadding(dp(7), 0, 0, 0)
                })
            })
            ui.tappable(this, 24f)
            ui.once(this) { openGame(e) }
            setOnLongClickListener { cardMenu(e); true }
        }
    }

    /** A game as a row of the list view: a small icon, the name, what it is and whether it runs. */
    private fun gameRow(e: GameEntry): View {
        val (verdict, color) = verdictText(e)
        return LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(Ui.SURFACE, Ui.LINE, dp(1).toFloat(), dp(20).toFloat())
            setPadding(dp(10), dp(10), dp(14), dp(10))
            addView(artwork(e, dp(13).toFloat(), small = true), LinearLayout.LayoutParams(dp(54), LinearLayout.LayoutParams.WRAP_CONTENT))
            addView(LinearLayout(this@LibraryActivity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), 0, 0, 0)
                addView(TextView(this@LibraryActivity).apply {
                    text = e.name
                    setTextColor(Ui.TEXT)
                    textSize = 15.5f
                    typeface = Ui.MEDIUM
                    maxLines = 1
                    ellipsize = android.text.TextUtils.TruncateAt.END
                })
                addView(TextView(this@LibraryActivity).apply {
                    text = GameLibrary.about(e)
                    setTextColor(Ui.MUTED)
                    textSize = 12f
                    maxLines = 1
                    ellipsize = android.text.TextUtils.TruncateAt.END
                    setPadding(0, dp(2), 0, 0)
                })
                addView(LinearLayout(this@LibraryActivity).apply {
                    orientation = LinearLayout.HORIZONTAL
                    gravity = Gravity.CENTER_VERTICAL
                    setPadding(0, dp(4), 0, 0)
                    addView(View(this@LibraryActivity).apply { background = RoundDrawable(color, 0, 0f, dp(4).toFloat()) },
                        LinearLayout.LayoutParams(dp(8), dp(8)))
                    addView(TextView(this@LibraryActivity).apply {
                        text = verdict + if (e.updated) tr(" · updated", " · обновлена", " · оновлено") else ""
                        setTextColor(color)
                        textSize = 12f
                        typeface = Ui.MEDIUM
                        maxLines = 1
                        ellipsize = android.text.TextUtils.TruncateAt.END
                        setPadding(dp(7), 0, 0, 0)
                    })
                })
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            addView(playButton(e), LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) })
            ui.tappable(this, 20f)
            ui.once(this) { openGame(e) }
            setOnLongClickListener { cardMenu(e); true }
        }
    }

    /** The icon taken from the game's .icns on a quiet square, or the first letter of its name when there is none. */
    private fun artwork(e: GameEntry, radius: Float, small: Boolean = false): View {
        val bmp = GameIcons.get(this, e.id)
        return SquareFrame(this).apply {
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, radius)
            roundClip(this, radius)
            val lp = FrameLayout.LayoutParams(FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT)
            if (bmp != null) {
                addView(ImageView(this@LibraryActivity).apply {
                    setImageBitmap(bmp)
                    scaleType = ImageView.ScaleType.FIT_CENTER
                    val pad = if (small) dp(4) else dp(10)
                    setPadding(pad, pad, pad, pad)
                }, lp)
            } else {
                addView(TextView(this@LibraryActivity).apply {
                    text = e.name.trim().take(1).uppercase()
                    setTextColor(Ui.ACCENT)
                    textSize = if (small) 22f else 46f
                    typeface = Ui.BOLD
                    gravity = Gravity.CENTER
                }, lp)
            }
            // A game that lives on a PC: a network mark in the corner.
            if (e.isNet) addView(ImageView(this@LibraryActivity).apply {
                setImageDrawable(IconDrawable(Icon.NETWORK, Ui.TEXT))
                val pad = if (small) dp(2) else dp(5)
                setPadding(pad, pad, pad, pad)
                background = RoundDrawable(Ui.alpha(Ui.BG, 0xCC), 0, 0f, dp(if (small) 8 else 12).toFloat())
                contentDescription = tr("Runs from a PC", "Запускается с ПК", "Запускається з ПК")
            }, FrameLayout.LayoutParams(dp(if (small) 18 else 28), dp(if (small) 18 else 28), Gravity.TOP or Gravity.START).apply {
                val m = if (small) dp(2) else dp(6)
                setMargins(m, m, 0, 0)
            })
        }
    }

    /** The round Play button of a card or row; a press asks first (the card is easy to touch by accident). */
    private fun playButton(e: GameEntry): View = ui.iconButton(Icon.PLAY, Ui.TEXT) {
        PlayConfirm(this, ui) { game, start -> showLaunchSplash(game, start) }.show(e)
    }.apply {
        background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(22).toFloat())
        contentDescription = tr("Play", "Играть", "Грати")
    }

    private fun openGame(e: GameEntry) {
        startActivity(Intent(this, MainActivity::class.java).putExtra(MainActivity.EXTRA_GAME_ID, e.id))
    }

    private fun cardMenu(e: GameEntry) {
        val items = arrayOf(tr("Open", "Открыть", "Відкрити"), tr("Details", "Сведения", "Відомості"), tr("Remove…", "Удалить…", "Видалити…"))
        AlertDialog.Builder(this)
            .setTitle(e.name)
            .setItems(items) { _, which ->
                when (which) {
                    0 -> openGame(e)
                    1 -> showDetails(e)
                    2 -> confirmRemove(e)
                }
            }
            .show()
    }

    private fun showDetails(e: GameEntry) {
        // The game's further programs (bundles under it in the same installation): named here, with their tiles on
        // the player's word.
        val partIds = GameLibrary.partsOf(games).filterValues { it == e.id }.keys
        val partNames = games.filter { it.id in partIds }
            .map { GameLibrary.bundleLabel(it.appDir, it.installDir).ifEmpty { it.name } }.sorted()
        val partsShown = GameLibrary.showsParts(this, e.id)
        fun text(cache: String): String = listOf(
            tr("Status", "Статус", "Статус") to (verdictLong(e) + if (e.problem.isNotEmpty()) "\n${e.shownProblem()}" else ""),
            tr("Profile", "Профиль", "Профіль") to e.profileId.ifEmpty { tr("none", "нет", "немає") },
            "Bundle id" to e.bundleId,
            tr("Version", "Версия", "Версія") to e.version.ifEmpty { "?" },
            tr("Engine", "Движок", "Рушій") to e.engine.ifEmpty { tr("not recognised", "не определён", "не визначено") },
            tr("Store", "Магазин", "Магазин") to e.store.ifEmpty { tr("not recognised", "не определён", "не визначено") },
            tr("Architecture", "Архитектура", "Архітектура") to e.arch,
            tr("Executable", "Исполняемый файл", "Виконуваний файл") to "${File(e.exePath).name} (${sizeText(e.exeSize)})",
            ".app" to e.appDir,
            tr("Game folder", "Папка игры", "Папка гри") to e.dataRoot,
        ).plus(if (e.isNet) listOf(tr("Runs from a PC", "Запускается с ПК", "Запускається з ПК") to
            ((NetHosts.find(this, e.netHost)?.let { "${it.name} (${it.addr})" } ?: e.netHost) +
                "\n" + e.netRoot + (if (e.netBase.isEmpty()) "" else "/" + e.netBase))) else emptyList())
            .plus(if (partNames.isEmpty()) emptyList() else listOf(
                tr("Other programs of this game", "Другие программы этой игры", "Інші програми цієї гри") to
                    (partNames.joinToString(", ") + "\n" + if (partsShown) tr("Each has a tile of its own in the library.",
                        "У каждой своя плитка в библиотеке.", "Кожна має власну плитку в бібліотеці.")
                    else tr("The game starts them from its own menu, so they have no tiles in the library.",
                        "Игра запускает их из своего меню, поэтому отдельных плиток в библиотеке у них нет.",
                        "Гра запускає їх зі свого меню, тому окремих плиток у бібліотеці вони не мають."))))
            .plus(tr("Machlator's data for this game", "Данные Machlator для этой игры", "Дані Machlator для цієї гри") to cache)
            .joinToString("\n\n") { (k, v) -> "$k\n$v" }

        val body = TextView(this).apply {
            text = text(tr("counting…", "считаю…", "рахую…"))
            textSize = 13f
            setLineSpacing(0f, 1.1f)
            setTextIsSelectable(true)
            setPadding(dp(24), dp(12), dp(24), dp(12))
        }
        val dialog = AlertDialog.Builder(this)
            .setTitle(e.name)
            .setView(ScrollView(this).apply { addView(body) })
            .setPositiveButton("OK", null)
            .apply {
                if (partNames.isNotEmpty()) {
                    setNeutralButton(if (partsShown) tr("Hide their tiles", "Скрыть их плитки", "Сховати їхні плитки")
                        else tr("Show their tiles", "Показать их плитки", "Показати їхні плитки")) { _, _ ->
                        GameLibrary.setShowsParts(this@LibraryActivity, e.id, !partsShown)
                        libraryChanged()
                    }
                }
            }
            .show()
        // Settings and caches of this game in the app's storage (thousands of shader files: summed off the UI thread).
        Thread {
            val dir = GameLibrary.gameDir(applicationContext, e.id)
            val bytes = dir.walkTopDown().filter { it.isFile }.sumOf { it.length() }
            runOnUiThread {
                if (dialog.isShowing) body.text = text(sizeText(bytes))
            }
        }.start()
    }

    /** From the library only, or with the game's files: [RemoveDialog] decides with the player what goes. */
    private fun confirmRemove(e: GameEntry) {
        RemoveDialog(this, ui) { libraryChanged() }.show(e)
    }

    // ---------------------------------------------------------------- adding games

    /** "+": a folder that already holds the game, or a disk image to unpack. */
    private fun addGame() {
        if (!hasAccess()) {
            Toast.makeText(this, tr("Grant file access first", "Сначала выдайте доступ к файлам", "Спочатку надайте доступ до файлів"), Toast.LENGTH_LONG).show()
            requestAccess()
            return
        }
        AlertDialog.Builder(this)
            .setTitle(tr("Add game", "Добавить игру", "Додати гру"))
            .setItems(arrayOf(
                tr("Folder with a game (.app)", "Папка с игрой (.app)", "Папка з грою (.app)"),
                tr("Disk image (.dmg): unpack and install", "Образ диска (.dmg): распаковать и установить",
                    "Образ диска (.dmg): розпакувати і встановити"),
                tr("From a PC over the local network", "С ПК по локальной сети", "З ПК локальною мережею"),
            )) { _, which ->
                if (which == 0) pickFolder()
                else if (which == 2) NetAddUi(this, ui) { libraryChanged() }.show()
                else startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                    addCategory(Intent.CATEGORY_OPENABLE)
                    type = "*/*"
                }, REQ_PICK_DMG)
            }
            .show()
    }

    private fun pickFolder() {
        if (!hasAccess()) {
            Toast.makeText(this, tr("Grant file access first", "Сначала выдайте доступ к файлам", "Спочатку надайте доступ до файлів"), Toast.LENGTH_LONG).show()
            requestAccess()
            return
        }
        startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), REQ_PICK_TREE)
    }

    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        val uri = data?.data
        if (resultCode != RESULT_OK || uri == null) return
        when (requestCode) {
            REQ_EXPORT_LAUNCHER_LOG -> launcherLog.exportTo(uri)
            REQ_PICK_DRIVER -> Components.installDriver(this, uri) { showComponents() }
            REQ_PICK_LSFG -> Components.installLsfgDll(this, uri) { showComponents() }
            REQ_PICK_INSTALL_DIR -> {
                val onPicked = pendingFolderPick
                pendingFolderPick = null
                val place = treePlace(uri)
                val path = place?.path
                if (path == null) {
                    folderWithoutPath(uri, place?.report.orEmpty())
                } else {
                    onPicked?.invoke(File(path))
                }
            }
            REQ_PICK_DMG -> {
                val path = dmgUi.documentPath(uri)
                val f = path?.let { File(it) }
                if (f == null || !f.isFile) {
                    AlertDialog.Builder(this)
                        .setTitle(tr("This file cannot be used", "Этот файл использовать нельзя", "Цей файл використати не можна"))
                        .setMessage(tr("The image must be an ordinary file in the phone's storage or on a memory card (it is " +
                            "cut while it is unpacked). In the picker open the phone's storage itself, not \"Downloads\" or " +
                            "\"Recent\", and choose the file there.\n\n$uri",
                            "Образ должен быть обычным файлом в памяти телефона или на карте памяти (он укорачивается по мере " +
                                "распаковки). В окне выбора откройте саму память телефона, а не «Загрузки» или «Недавние», и " +
                                "выберите файл там.\n\n$uri",
                            "Образ має бути звичайним файлом у пам'яті телефона або на карті пам'яті (він вкорочується в " +
                            "міру розпакування). У вікні вибору відкрийте саму пам'ять телефона, а не «Завантаження» чи " +
                            "«Нещодавні», і виберіть файл там.\n\n$uri"))
                        .setPositiveButton("OK", null)
                        .show()
                } else {
                    dmgUi.offer(f)
                }
            }
            REQ_PICK_TREE -> {
                val place = treePlace(uri)
                val path = place?.path
                if (path == null) {
                    folderWithoutPath(uri, place?.report.orEmpty())
                } else {
                    scanFolder(File(path))
                }
            }
        }
    }

    /** The folder chosen in the system's picker as a path: the phone's storage, a memory card or a USB drive. */
    private fun treePlace(uri: Uri): StorageVolumes.Found? =
        runCatching { DocumentsContract.getTreeDocumentId(uri) }.getOrNull()?.let { StorageVolumes.resolve(this, it, folder = true) }

    /** [tried]: the places looked at and what the system answered, for a report from the player. */
    private fun folderWithoutPath(uri: Uri, tried: String) {
        AlertDialog.Builder(this)
            .setTitle(tr("This folder cannot be used", "Эту папку использовать нельзя", "Цю папку використати не можна"))
            .setMessage(tr("The phone does not let the app open this place as ordinary files. Choose a folder in the phone's " +
                "storage, on a memory card or on a USB drive.",
                "Телефон не даёт приложению открыть это место как обычные файлы. Выберите папку в памяти телефона, на карте " +
                    "памяти или на USB-накопителе.",
                "Телефон не дає застосунку відкрити це місце як звичайні файли. Виберіть папку в пам'яті телефона, на карті " +
                    "пам'яті або на USB-накопичувачі.") + "\n\n" + tried.ifEmpty { uri.toString() })
            .setPositiveButton("OK", null)
            .show()
    }

    private fun scanFolder(folder: File) {
        val cancelled = java.util.concurrent.atomic.AtomicBoolean(false)
        val progress = AlertDialog.Builder(this)
            .setTitle(tr("Looking for games", "Ищу игры", "Шукаю ігри"))
            .setMessage(tr("${folder.absolutePath}\n.app bundles, ${MacBundles.MAX_DEPTH} levels deep…",
                "${folder.absolutePath}\nБандлы .app, на ${MacBundles.MAX_DEPTH} уровня вглубь…",
                "${folder.absolutePath}\nБандли .app, на ${MacBundles.MAX_DEPTH} рівні вглиб…"))
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати")) { _, _ -> cancelled.set(true) }
            .setOnCancelListener { cancelled.set(true) }
            .show()
        Thread {
            // Every executable scan happens here, off the UI thread.
            val found = runCatching { MacBundles.scan(folder) { cancelled.get() } }.getOrDefault(emptyList())
            runOnUiThread {
                if (progress.isShowing) progress.dismiss()
                if (!cancelled.get() && !isFinishing && !isDestroyed) offerFound(folder, found)
            }
        }.start()
    }

    private fun offerFound(folder: File, found: List<MacBundle>) {
        if (found.isEmpty()) {
            // No unpacked game, but a disk image in the folder: offer to install from it.
            val images = runCatching {
                folder.walkTopDown().maxDepth(2).filter { it.isFile && it.name.endsWith(".dmg", ignoreCase = true) }.take(8).toList()
            }.getOrDefault(emptyList())
            if (images.isNotEmpty()) {
                AlertDialog.Builder(this)
                    .setTitle(tr("A disk image is here", "Здесь лежит образ диска", "Тут лежить образ диска"))
                    .setItems(images.map { "${it.name} · ${sizeText(it.length())}" }.toTypedArray()) { _, i -> dmgUi.offer(images[i]) }
                    .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
                    .show()
                return
            }
            AlertDialog.Builder(this)
                .setTitle(tr("No games found", "Игры не найдены", "Ігор не знайдено"))
                .setMessage(tr("${folder.absolutePath} has no .app folder with Contents/Info.plist within " +
                    "${MacBundles.MAX_DEPTH} levels. Choose the folder that holds the game's .app.",
                    "В ${folder.absolutePath} нет папки .app с Contents/Info.plist на глубине до " +
                        "${MacBundles.MAX_DEPTH} уровней. Выберите папку, в которой лежит .app игры.",
                    "У ${folder.absolutePath} немає папки .app із Contents/Info.plist на глибині до ${MacBundles.MAX_DEPTH} " +
                    "рівнів. Виберіть папку, в якій лежить .app гри."))
                .setPositiveButton("OK", null)
                .show()
            return
        }
        // Every bundle found, also two with one bundle id: they may be two games (The Long Dark and its Episode 5 build;
        // up to 0.3.58 only the first was offered). The list below shows each one's folder, for a second copy of a game.
        val bundles = found
        if (bundles.size == 1) {
            addBundles(bundles)
            return
        }
        val checked = BooleanArray(bundles.size) { true }
        val labels = bundles.map { b ->
            "${b.name}${if (b.version.isNotEmpty()) " " + b.version else ""}\n${b.appDir.absolutePath}" +
                ((when { L10n.russian -> b.problemRu; L10n.ukrainian -> b.problemUk; else -> null } ?: b.problem)?.let { "\n$it" } ?: "")
        }.toTypedArray()
        AlertDialog.Builder(this)
            .setTitle(tr("Found ${bundles.size} games", "Найдено игр: ${bundles.size}", "Знайдено ігор: ${bundles.size}"))
            .setMultiChoiceItems(labels, checked) { _, i, on -> checked[i] = on }
            .setPositiveButton(tr("Add", "Добавить", "Додати")) { _, _ -> addBundles(bundles.filterIndexed { i, _ -> checked[i] }, bundles) }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }

    /** [together]: every bundle found in the folder the player chose; those are not each other's replacement. */
    private fun addBundles(bundles: List<MacBundle>, together: List<MacBundle> = bundles) {
        if (bundles.isEmpty()) return
        Thread {
            val beside = together.map { it.appDir }
            val added = bundles.map { GameLibrary.add(applicationContext, it, beside = beside) }
            runOnUiThread {
                if (isFinishing || isDestroyed) return@runOnUiThread
                games = GameLibrary.load(this)
                showGames()
                val broken = added.filter { it.problem.isNotEmpty() }
                val text = if (added.size == 1) {
                    val e = added[0]
                    if (e.problem.isNotEmpty()) tr("${e.name} added, but it will not run: ${e.shownProblem()}",
                        "${e.name} добавлена, но не запустится: ${e.shownProblem()}",
                        "${e.name} додано, але вона не запуститься: ${e.shownProblem()}")
                    else tr("${e.name} added", "${e.name} добавлена", "${e.name} додано")
                } else {
                    tr("Added ${added.size} games", "Добавлено игр: ${added.size}", "Додано ігор: ${added.size}") +
                        if (broken.isNotEmpty()) tr(" (${broken.size} will not run)", " (не запустятся: ${broken.size})",
                            " (не запустяться: ${broken.size})") else ""
                }
                Toast.makeText(this, text, Toast.LENGTH_LONG).show()
            }
        }.start()
    }

    // ---------------------------------------------------------------- components

    private fun showComponents() {
        componentsStale = false
        val col = componentsBody
        col.removeAllViews()
        col.addView(ui.screenTitle(tr("Components", "Компоненты", "Компоненти"), tr("Shared by all games", "Общие для всех игр", "Спільні для всіх ігор"), compact = ui.landscape))
        col.addView(spacer(if (ui.landscape) 10 else 18))

        val drv = ui.panel()
        drv.addView(ui.header("", tr("Vulkan drivers", "Драйверы Vulkan", "Драйвери Vulkan"), "adrenotools"))
        // The phone's own driver is not listed (the player's remark: it is there anyway); only what was installed here.
        val drivers = DriverStore.list(this)
        if (drivers.isEmpty()) drv.addView(ui.body(tr("No drivers installed yet: games use the phone's own driver.",
            "Драйверы пока не установлены: игры работают на драйвере телефона.",
            "Драйвери поки не встановлено: ігри працюють на драйвері телефона."), Ui.MUTED, 13.5f))
        for ((n, d) in drivers.withIndex()) {
            val meta = listOf(d.vendor, d.driverVersion, sizeText(d.sizeBytes)).filter { it.isNotBlank() }
                .joinToString(" · ")
            val warn = if (d.minApi > Build.VERSION.SDK_INT) tr("Needs Android API ${d.minApi}+", "Требует Android API ${d.minApi}+",
                "Потребує Android API ${d.minApi}+") else null
            if (n > 0) drv.addView(ui.divider())
            drv.addView(componentRow(d.name, meta, warn) {
                Components.confirmDeleteDriver(this, d) { showComponents() }
            })
        }
        drv.addView(ui.ghost(tr("Install from a .zip file", "Установить из файла .zip", "Встановити з файлу .zip")) {
            startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*"
                putExtra(Intent.EXTRA_MIME_TYPES, arrayOf("application/zip", "application/x-zip-compressed", "application/octet-stream"))
            }, REQ_PICK_DRIVER)
        }, ui.full(View(this), 14))
        drv.addView(ui.body(tr("adrenotools packages (.zip with meta.json): Mesa Turnip, Qualcomm. Which driver a game " +
            "uses is chosen on that game's Graphics page. If a driver fails to load, the game starts on the system " +
            "driver and the log says why.",
            "Пакеты adrenotools (.zip с meta.json): Mesa Turnip, Qualcomm. Какой драйвер использует игра, выбирается " +
                "на странице «Графика» этой игры. Если драйвер не загрузится, игра запустится на системном — причина " +
                "будет в логе.",
            "Пакети adrenotools (.zip із meta.json): Mesa Turnip, Qualcomm. Який драйвер використовує гра, вибирається на " +
            "сторінці «Графіка» цієї гри. Якщо драйвер не завантажиться, гра запуститься на системному — причина буде в " +
            "лозі."), Ui.DIM, 12f))
        col.addView(drv, ui.panelLp())

        val fg = ui.panel()
        fg.addView(ui.header("", tr("Frame generation", "Генерация кадров", "Генерація кадрів"), "LSFG"))
        val dll = Components.lsfgDll(this)
        fg.addView(componentRow("Lossless.dll",
            if (dll.exists()) tr("Installed · ", "Установлен · ", "Встановлено · ") + sizeText(dll.length())
            else tr("Not installed: LSFG frame generation is unavailable", "Не установлен — генерация кадров LSFG недоступна",
                "Не встановлено — генерація кадрів LSFG недоступна"),
            null,
            if (dll.exists()) ({ Components.confirmDeleteLsfg(this) { showComponents() } }) else null))
        fg.addView(ui.ghost(tr("Choose Lossless.dll", "Выбрать Lossless.dll", "Вибрати Lossless.dll")) {
            startActivityForResult(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                addCategory(Intent.CATEGORY_OPENABLE)
                type = "*/*"
            }, REQ_PICK_LSFG)
        }, ui.full(View(this), 14))
        fg.addView(ui.body(tr("LSFG (Lossless Scaling 3.1) inserts frames between the game's frames. Its shaders come " +
            "from your own Lossless.dll, from the folder of the Lossless Scaling program installed through Steam; " +
            "the file is not part of the app.",
            "LSFG (Lossless Scaling 3.1) вставляет кадры между кадрами игры. Шейдеры берутся из вашего файла " +
                "Lossless.dll из папки программы Lossless Scaling, установленной в Steam; в приложение он не входит.",
            "LSFG (Lossless Scaling 3.1) вставляє кадри між кадрами гри. Шейдери беруться з вашого файлу Lossless.dll із " +
            "папки програми Lossless Scaling, встановленої в Steam; до застосунку він не входить."),
            Ui.DIM, 12f))
        col.addView(fg, ui.panelLp())

        if (ui.landscape) ui.twoColumns(col, 2, contentWidth())
    }

    /** A component in a list: name, a quiet line, an optional warning, and a delete button when it can be removed. */
    private fun componentRow(name: String, meta: String, warning: String?, onDelete: (() -> Unit)?): View =
        LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, dp(6), 0, dp(6))
            addView(LinearLayout(this@LibraryActivity).apply {
                orientation = LinearLayout.VERTICAL
                addView(TextView(this@LibraryActivity).apply {
                    text = name
                    setTextColor(Ui.TEXT)
                    textSize = 15f
                    typeface = Ui.MEDIUM
                })
                if (meta.isNotEmpty()) addView(TextView(this@LibraryActivity).apply {
                    text = meta
                    setTextColor(Ui.MUTED)
                    textSize = 12.5f
                    setPadding(0, dp(2), 0, 0)
                })
                if (warning != null) addView(TextView(this@LibraryActivity).apply {
                    text = warning
                    setTextColor(Ui.WARN)
                    textSize = 12.5f
                    setPadding(0, dp(2), 0, 0)
                })
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (onDelete != null) addView(ui.iconButton(Icon.TRASH, Ui.DANGER) { onDelete() })
        }

    // ---------------------------------------------------------------- settings

    /** The inside of the "Version and updates" panel, filled again at each step of the update ([showUpdate]). */
    private lateinit var updateBox: LinearLayout

    /**
     * The "Version and updates" panel: the installed version large with a state mark beside it; when a newer version
     * is out, a card of it (version, test-build mark, size, date, the first lines of its notes) with the one action
     * and the download's progress; the channel (releases only, or test builds too); "Check" and "All versions".
     */
    private fun showUpdate() {
        // The Settings page is filled when it is first looked at: until then there is no panel to draw into.
        if (!::updateBox.isInitialized) return
        val box = updateBox
        box.removeAllViews()
        val u = AppUpdate
        val installed = u.installed(this)
        val supported = u.supported(this)
        val latest = u.latest
        val fresh = supported && u.available(this)
        val busy = u.state != AppUpdate.State.IDLE
        val error = u.error
        val tests = u.testBuilds(this)

        // The installed version and what is known about it.
        val (mark, markColor) = when {
            !supported -> null to Ui.MUTED
            u.state == AppUpdate.State.CHECKING -> tr("Checking…", "Проверка…", "Перевірка…") to Ui.MUTED
            fresh -> tr("Update available", "Есть обновление", "Є оновлення") to Ui.ACCENT
            error != null && latest == null -> tr("Not checked", "Не проверено", "Не перевірено") to Ui.WARN
            latest == null -> null to Ui.MUTED
            else -> tr("Up to date", "Актуальная", "Актуальна") to Ui.OK
        }
        box.addView(LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(LinearLayout(this@LibraryActivity).apply {
                orientation = LinearLayout.VERTICAL
                addView(TextView(this@LibraryActivity).apply {
                    text = installed
                    setTextColor(Ui.TEXT)
                    textSize = 28f
                    typeface = Ui.BOLD
                })
                addView(TextView(this@LibraryActivity).apply {
                    text = tr("Installed version", "Установленная версия", "Встановлена версія")
                    setTextColor(Ui.MUTED)
                    textSize = 12.5f
                })
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (mark != null) addView(ui.pill(mark, markColor))
        })
        if (!supported) {
            box.addView(ui.body(tr("This copy is built under another app name; releases cannot update it.",
                "Эта копия собрана под другим именем приложения, релизы её не обновляют.",
                "Цю копію зібрано під іншим ім'ям застосунку, релізи її не оновлюють."), Ui.MUTED, 12.5f))
            return
        }

        if (latest != null && fresh) box.addView(updateCard(latest, busy), ui.full(View(this), 14))
        else if (u.state == AppUpdate.State.CHECKING) {
            box.addView(ui.body(tr("Asking GitHub…", "Спрашиваю GitHub…", "Питаю GitHub…"), Ui.MUTED, 12.5f), ui.full(View(this), 10))
        } else if (latest != null) {
            val line = when {
                AppRelease.newer(installed, latest.version) && !tests -> tr(
                    "This copy is a test build, newer than the latest release ${latest.version}. Turn on test builds below to get the next ones.",
                    "Это тестовая сборка, новее последнего релиза ${latest.version}. Чтобы получать следующие, включите тестовые сборки ниже.",
                    "Це тестова збірка, новіша за останній реліз ${latest.version}. Щоб отримувати наступні, увімкніть тестові збірки нижче.")
                tests -> tr("No newer release or test build than this one.", "Новее этой версии нет ни релиза, ни тестовой сборки.",
                    "Новішої за цю версію немає ні релізу, ні тестової збірки.")
                else -> tr("No newer release than this one.", "Новее этой версии релизов нет.", "Новіших за цю версію релізів немає.")
            }
            box.addView(ui.body(line + checkedText(), Ui.MUTED, 12.5f), ui.full(View(this), 10))
        }
        if (error != null) box.addView(ui.body(tr("Did not work: ", "Не получилось: ", "Не вийшло: ") + error, Ui.WARN, 12.5f), ui.full(View(this), 8))

        // The channel.
        box.addView(ui.label(tr("What to offer", "Что предлагать", "Що пропонувати"), top = 16))
        box.addView(ui.segmented(listOf(tr("Releases", "Релизы", "Релізи"), tr("Test builds too", "И тестовые сборки", "І тестові збірки")),
            if (tests) 1 else 0) { i ->
            if (!u.setTestBuilds(this, i == 1)) {
                Toast.makeText(this, tr("Wait until the update in progress is done.", "Дождитесь конца текущего обновления.",
                    "Дочекайтеся кінця поточного оновлення."), Toast.LENGTH_SHORT).show()
            }
            showUpdate()
        }.first)
        box.addView(ui.body(if (tests) tr(
            "Test builds (GitHub's pre-releases) bring fixes earlier, but nobody has tried them on a phone yet. If one breaks a game, " +
                "switch back to releases: the next release will update this copy as usual.",
            "Тестовые сборки (pre-release на GitHub) приносят исправления раньше, но на телефоне их ещё никто не проверял. Если сборка " +
                "что-то сломает, вернитесь к релизам: следующий релиз обновит эту копию как обычно.",
            "Тестові збірки (pre-release на GitHub) приносять виправлення раніше, але на телефоні їх ще ніхто не перевіряв. Якщо збірка " +
                "щось зламає, поверніться до релізів: наступний реліз оновить цю копію як зазвичай.")
        else tr("Only releases: versions that were tried before they came out.",
            "Только релизы: версии, проверенные перед выходом.",
            "Лише релізи: версії, перевірені перед виходом."), Ui.DIM, 12f))

        box.addView(ui.row(
            ui.ghost(tr("Check now", "Проверить", "Перевірити")) { u.check(this) }.apply { isEnabled = !busy },
            ui.ghost(tr("All versions", "Все версии", "Усі версії")) { openLink(AppUpdate.RELEASES_PAGE) },
        ), ui.full(View(this), 6))
    }

    /** " · checked at 21:30" after the last answer from GitHub, empty before it. */
    private fun checkedText(): String {
        val t = AppUpdate.checkedWall
        if (t == 0L) return ""
        val time = android.text.format.DateFormat.getTimeFormat(this).format(java.util.Date(t))
        return tr(" Checked at $time.", " Проверено в $time.", " Перевірено о $time.")
    }

    /** "11 Dec 2026" in the launcher's language, from GitHub's "published_at"; empty when there is none. */
    private fun releaseDate(iso: String): String = runCatching {
        java.time.Instant.parse(iso).atZone(java.time.ZoneId.systemDefault()).toLocalDate().format(
            java.time.format.DateTimeFormatter.ofLocalizedDate(java.time.format.FormatStyle.MEDIUM)
                .withLocale(java.util.Locale.forLanguageTag(L10n.language)))
    }.getOrDefault("")

    /** The card of a newer version: what it is, its notes, and the one action (or the progress of it). */
    private fun updateCard(r: AppRelease, busy: Boolean): View {
        val u = AppUpdate
        val card = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(16).toFloat())
            setPadding(dp(14), dp(12), dp(14), dp(14))
        }
        card.addView(LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(TextView(this@LibraryActivity).apply {
                text = "Machlator ${r.version}"
                setTextColor(Ui.TEXT)
                textSize = 16f
                typeface = Ui.BOLD
            }, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            if (r.prerelease) addView(ui.pill(tr("Test build", "Тестовая сборка", "Тестова збірка"), Ui.WARN))
        })
        card.addView(ui.body(listOf(sizeText(r.size), releaseDate(r.published)).filter { it.isNotEmpty() }.joinToString(" · "), Ui.MUTED, 12.5f))
        if (r.notes.isNotEmpty()) card.addView(ui.body(r.notes, Ui.TEXT, 13f).apply { setPadding(0, dp(8), 0, 0) })
        card.addView(TextView(this).apply {
            text = tr("All changes on GitHub ›", "Все изменения на GitHub ›", "Усі зміни на GitHub ›")
            setTextColor(Ui.ACCENT2)
            textSize = 12.5f
            typeface = Ui.MEDIUM
            setPadding(0, dp(8), 0, dp(4))
            ui.once(this) { openLink(r.page) }
        })

        val step = when (u.state) {
            AppUpdate.State.DOWNLOADING -> tr("Downloading", "Загрузка", "Завантаження") +
                " · ${(u.share * 100).toInt()}% · ${sizeText((u.share * r.size).toLong())} / ${sizeText(r.size)}"
            AppUpdate.State.VERIFYING -> tr("Checking the file…", "Проверяю файл…", "Перевіряю файл…")
            AppUpdate.State.INSTALLING -> tr("Handing it to Android…", "Передаю в Android…", "Передаю в Android…")
            else -> null
        }
        if (busy && step != null) {
            card.addView(progressBar(if (u.state == AppUpdate.State.DOWNLOADING) u.share else 1f), ui.full(View(this), 12))
            card.addView(ui.body(step, Ui.MUTED, 12.5f))
        } else if (!busy) {
            card.addView(ui.primary(
                if (u.ready) tr("Install ${r.version}", "Установить ${r.version}", "Встановити ${r.version}")
                else tr("Download and install", "Скачать и установить", "Завантажити й встановити")) {
                if (u.ready) installUpdate() else u.download(this) {
                    // Android's question can only be shown over a visible launcher: otherwise "Install" waits here.
                    runOnUiThread { if (AppUpdate.onChange != null && !isFinishing && !isDestroyed) installUpdate() }
                }
            }, ui.full(View(this), 12))
            card.addView(ui.body(tr("Games, saves and settings stay.", "Игры, сохранения и настройки останутся.",
                "Ігри, збереження та налаштування залишаться."), Ui.DIM, 12f).apply { gravity = Gravity.CENTER_HORIZONTAL })
        }
        return card
    }

    /** A thin bar filled to [share] (0..1) with the accent. */
    private fun progressBar(share: Float): View {
        val s = share.coerceIn(0f, 1f)
        return LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            background = RoundDrawable(Ui.LINE, 0, 0f, dp(3).toFloat())
            addView(View(this@LibraryActivity).apply { background = RoundDrawable(Ui.ACCENT, 0, 0f, dp(3).toFloat()) },
                LinearLayout.LayoutParams(0, dp(6), s))
            addView(View(this@LibraryActivity), LinearLayout.LayoutParams(0, dp(6), 1f - s))
        }
    }

    /** The installation closes the whole app: not under a running game or files being written. */
    private fun installUpdate() {
        val why = when {
            gameRunning() -> tr("A game is running. Close it first.", "Запущена игра. Сначала закройте её.", "Запущено гру. Спочатку закрийте її.")
            DmgInstallJob.running || StoreJob.active != null || GameRemoval.jobs.isNotEmpty() ->
                tr("A game is being downloaded, installed or deleted. Wait for it or pause it, then install the update.",
                    "Игра скачивается, устанавливается или удаляется. Дождитесь конца или поставьте на паузу, затем установите обновление.",
                    "Гра завантажується, встановлюється або видаляється. Дочекайтеся кінця або поставте на паузу, потім встановіть оновлення.")
            else -> null
        }
        if (why != null) {
            Toast.makeText(this, why, Toast.LENGTH_LONG).show()
            showUpdate()
        } else AppUpdate.install(this)
    }

    private fun showSettings() {
        settingsStale = false
        val col = settingsBody
        col.removeAllViews()
        col.addView(ui.screenTitle(tr("Settings", "Настройки", "Налаштування"),
            tr("The launcher's own; a game's settings are on its screen", "Самого лаунчера; настройки игры — на её экране",
                "Самого лаунчера; налаштування гри — на її екрані"),
            compact = ui.landscape))
        col.addView(spacer(if (ui.landscape) 10 else 18))

        val update = ui.panel()
        update.addView(ui.header("", tr("Version and updates", "Версия и обновления", "Версія та оновлення")))
        updateBox = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        update.addView(updateBox)
        update.addView(ui.body(tr("New versions come from the project's page on GitHub; each download is checked before Android installs it.",
            "Новые версии берутся со страницы проекта на GitHub; каждая загрузка проверяется перед установкой.",
            "Нові версії беруться зі сторінки проєкту на GitHub; кожне завантаження перевіряється перед встановленням."), Ui.DIM, 12f))
        showUpdate()
        col.addView(update, ui.panelLp())

        val lang = ui.panel()
        lang.addView(ui.header("", tr("Language", "Язык", "Мова")))
        // A drop-down (user, 2026-12-10): the row of cells had no room for a third language.
        lang.addView(ui.select(L10n.LANGUAGES.map { it.second }, L10n.LANGUAGES.indexOfFirst { it.first == L10n.language }.coerceAtLeast(0)) { i ->
            val code = L10n.LANGUAGES[i].first
            if (L10n.language != code) {
                L10n.set(this, code)
                recreate()
            }
        }.first)
        col.addView(lang, ui.panelLp())

        // Where games unpacked from disk images go. Each installation can still name another folder.
        val install = ui.panel()
        install.addView(ui.header("", tr("Installing games", "Установка игр", "Встановлення ігор")))
        val installDir = DmgInstallUi.defaultInstallDir(this)
        val custom = installDir.absolutePath != DmgInstallUi.builtInInstallDir().absolutePath
        install.addView(ui.label(tr("Folder for installed games", "Папка для устанавливаемых игр", "Папка для встановлюваних ігор"), top = 0))
        install.addView(ui.body(installDir.absolutePath, Ui.TEXT, 13.5f).apply { setTextIsSelectable(true) })
        install.addView(ui.body(tr("Free: ", "Свободно: ", "Вільно: ") + sizeText(DmgInstallUi.freeBytes(installDir)), Ui.MUTED, 12.5f))
        val installButtons = arrayListOf<View>(ui.ghost(tr("Choose a folder", "Выбрать папку", "Вибрати папку")) {
            pickInstallFolder { chosen ->
                val why = DmgInstallUi.folderProblem(chosen)
                if (why != null) {
                    AlertDialog.Builder(this)
                        .setTitle(tr("This folder cannot be used", "Эту папку использовать нельзя", "Цю папку використати не можна"))
                        .setMessage("${chosen.absolutePath}: $why")
                        .setPositiveButton("OK", null)
                        .show()
                } else {
                    DmgInstallUi.setDefaultInstallDir(this, chosen)
                    showSettings()
                }
            }
        })
        if (custom) installButtons += ui.ghost(tr("Back to the standard one", "Вернуть стандартную", "Повернути стандартну"), Ui.MUTED) {
            DmgInstallUi.setDefaultInstallDir(this, null)
            showSettings()
        }
        install.addView(ui.row(*installButtons.toTypedArray()))
        install.addView(ui.body(tr("A game installed from a disk image (.dmg) gets a folder of its own here: <folder>/<Name>/<Name>.app. " +
            "The standard folder is ${DmgInstallUi.builtInInstallDir().absolutePath}. Another folder can also be chosen for one " +
            "installation, in its dialog. Games already in the library stay where they are.",
            "Игра, установленная из образа (.dmg), получает здесь свою папку: <папка>/<Имя>/<Имя>.app. Стандартная папка — " +
                "${DmgInstallUi.builtInInstallDir().absolutePath}. Другую папку можно выбрать и для одной установки, в её окне. " +
                "Игры, уже добавленные в библиотеку, остаются на своих местах.",
            "Гра, встановлена з образу (.dmg), отримує тут свою папку: <папка>/<Назва>/<Назва>.app. Стандартна папка — " +
            "${DmgInstallUi.builtInInstallDir().absolutePath}. Іншу папку можна вибрати й для одного встановлення, у його " +
            "вікні. Ігри, вже додані до бібліотеки, залишаються на своїх місцях."), Ui.DIM, 12f))
        col.addView(install, ui.panelLp())

        // Downloads from the stores: whether a mobile or metered network (a phone's hotspot too) may be used.
        val net = ui.panel()
        net.addView(ui.header("", tr("Downloads", "Загрузки", "Завантаження")))
        net.addView(ui.toggle(tr("Download over mobile data", "Загрузка через мобильную сеть", "Завантаження через мобільну мережу"),
            tr("Also on a mobile or metered network (a hotspot too). Off: downloads wait for Wi‑Fi and continue by themselves when it is back.",
                "Также через мобильную или лимитную сеть (в том числе точку доступа). Выключено: загрузки ждут Wi‑Fi и продолжаются сами, когда он появится.",
                "Також через мобільну або лімітну мережу (зокрема точку доступу). Вимкнено: завантаження чекають Wi‑Fi і " +
                "продовжуються самі, коли він з'явиться."),
            StoreNet.allowMobile(this)) { on -> StoreNet.setAllowMobile(this, on) }.first)
        col.addView(net, ui.panelLp())

        val access = ui.panel()
        access.addView(ui.header("", tr("File access", "Доступ к файлам", "Доступ до файлів")))
        access.addView(ui.stat(tr("Access to all files", "Доступ ко всем файлам", "Доступ до всіх файлів"),
            if (hasAccess()) tr("Granted", "Выдан", "Надано") else tr("Not granted", "Не выдан", "Не надано"), if (hasAccess()) Ui.OK else Ui.DANGER))
        access.addView(ui.body(tr("Needed to read the games you add and to write logs into the game's folder. Game " +
            "files are only read.",
            "Нужен, чтобы читать добавленные игры и писать логи в папку игры. Файлы игр только читаются.",
            "Потрібен, щоб читати додані ігри й писати логи в папку гри. Файли ігор лише читаються."), Ui.DIM, 12f))
        if (!hasAccess()) {
            access.addView(ui.ghost(tr("Grant file access", "Выдать доступ к файлам", "Надати доступ до файлів")) { requestAccess() }, ui.full(View(this), 12))
        }
        col.addView(access, ui.panelLp())

        // Machlator's logs and shader dumps of every game (LogCleanup: only our own files inside the logs folders).
        val logs = ui.panel()
        logs.addView(ui.header("", tr("Logs", "Логи", "Логи")))
        // The launcher's own log first: shared, saved or copied here, as a game's log is on that game's Logs page
        // (user, 2026-12-13). Its folder is closed to the phone's file managers, so without this it could not be sent.
        launcherLog.build(logs)
        logs.addView(ui.divider())
        logs.addView(ui.label(tr("Clean-up", "Очистка", "Очищення"), top = 4))
        val logsSize = ui.body(tr("Counting…", "Считаю…", "Рахую…"), Ui.MUTED, 12.5f).apply { setPadding(0, 0, 0, 0) }
        logs.addView(logsSize)
        fun countLogs() {
            val running = gameRunning()
            Thread {
                val s = runCatching { LogCleanup.scan(applicationContext, null, running) }.getOrNull()
                runOnUiThread {
                    logsSize.text = if (s == null) tr("Could not count", "Не удалось посчитать", "Не вдалося порахувати")
                        else tr("Logs of all games and of the launcher: ", "Логи всех игр и лаунчера: ", "Логи всіх ігор і лаунчера: ") +
                            filesText(s.files) + ", " + sizeText(s.bytes)
                }
            }.start()
        }
        countLogs()
        logs.addView(ui.ghost(tr("Delete all logs", "Удалить все логи", "Видалити всі логи")) {
            // The launcher's own log goes with them: the line above says so again once they are gone.
            LogCleanup.confirmAndDelete(this, null, gameRunning()) { countLogs(); launcherLog.refresh() }
        }, ui.full(View(this), 12))
        logs.addView(ui.body(tr("Machlator's run logs and shader dumps in each game's logs folder, and the app's own logs. " +
            "Games, saves, settings and shader caches are not touched.",
            "Логи запусков и дампы шейдеров Machlator в папке logs каждой игры и логи самого приложения. " +
                "Игры, сохранения, настройки и кэши шейдеров не трогаются.",
            "Логи запусків і дампи шейдерів Machlator у папці logs кожної гри та логи самого застосунку. Ігри, збереження, " +
            "налаштування і кеші шейдерів не чіпаються."), Ui.DIM, 12f))
        col.addView(logs, ui.panelLp())

        val about = ui.panel()
        about.addView(ui.header("", tr("About", "О приложении", "Про застосунок")))
        about.addView(ui.stat("Machlator", runCatching { packageManager.getPackageInfo(packageName, 0).versionName }.getOrNull() ?: "?", Ui.TEXT))
        about.addView(ui.stat(tr("Phone", "Телефон", "Телефон"), "${Build.MANUFACTURER} ${Build.MODEL}", Ui.TEXT))
        about.addView(ui.stat(tr("Processor", "Процессор", "Процесор"), SocNames.brand(), Ui.TEXT))
        about.addView(ui.stat("Android", Build.VERSION.RELEASE ?: "?", Ui.TEXT))
        about.addView(ui.row(
            ui.ghost(tr("Project page", "Страница проекта", "Сторінка проєкту")) { openLink(PROJECT_URL) },
            ui.ghost(tr("Report a problem", "Сообщить об ошибке", "Повідомити про помилку")) { openLink("$PROJECT_URL/issues") },
        ))
        about.addView(ui.ghost(tr("Licences", "Лицензии", "Ліцензії"), Ui.MUTED) { showLicences() }, ui.full(View(this), 8))
        about.addView(ui.body(tr("Free and open source. Machlator contains no game files: you play your own copies of the games.",
            "Бесплатно, с открытым исходным кодом. В Machlator нет файлов игр: вы играете в свои копии игр.",
            "Безкоштовно, з відкритим вихідним кодом. У Machlator немає файлів ігор: ви граєте у свої копії ігор."), Ui.DIM, 12f))
        col.addView(about, ui.panelLp())
        if (ui.landscape) ui.twoColumns(col, 2, contentWidth())
    }

    /** Opens [url] in the phone's browser; a phone without one says so instead of failing silently. */
    private fun openLink(url: String) {
        runCatching { startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(url))) }.onFailure {
            Toast.makeText(this, tr("No app can open $url", "Нет приложения, которое откроет $url", "Немає застосунку, який відкриє $url"), Toast.LENGTH_LONG).show()
        }
    }

    /** The licence texts that travel inside the APK (assets/licenses/, put there by tools/build_apk.py). */
    private fun showLicences() {
        val names = runCatching { assets.list("licenses")?.sorted() }.getOrNull().orEmpty()
        if (names.isEmpty()) {
            Toast.makeText(this, tr("No licence texts in this build", "В этой сборке нет текстов лицензий", "У цій збірці немає текстів ліцензій"), Toast.LENGTH_SHORT).show()
            return
        }
        AlertDialog.Builder(this)
            .setTitle(tr("Licences", "Лицензии", "Ліцензії"))
            .setItems(names.toTypedArray()) { _, which ->
                val text = runCatching { assets.open("licenses/${names[which]}").bufferedReader().use { it.readText() } }
                    .getOrElse { it.message ?: "?" }
                val body = TextView(this).apply {
                    this.text = text
                    textSize = 11.5f
                    typeface = Ui.MONO
                    setTextIsSelectable(true)
                    setPadding(dp(20), dp(12), dp(20), dp(12))
                }
                AlertDialog.Builder(this).setTitle(names[which]).setView(ScrollView(this).apply { addView(body) })
                    .setPositiveButton("OK", null).show()
            }
            .show()
    }
}
