package com.winlator.star.androidgames

import android.content.ActivityNotFoundException
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.pm.ApplicationInfo
import android.content.pm.PackageManager
import android.content.res.Resources
import android.content.res.XmlResourceParser
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Rect
import android.net.Uri
import android.os.Bundle
import android.util.Log
import android.util.LruCache
import androidx.core.graphics.drawable.toBitmap
import com.winlator.star.container.Container
import com.winlator.star.container.ContainerManager
import com.winlator.star.container.Shortcut
import com.winlator.star.core.FileUtils
import org.json.JSONObject
import org.xmlpull.v1.XmlPullParser
import java.io.File

/**
 * Android games in the Games list ("+" → Add Android game). An entry is a plain `.desktop` shortcut
 * (see [AndroidGameEntry]). Tapping one starts the app the normal Android way, as its own task —
 * nothing runs inside Bannerlator.
 *
 * The entries live in their own home, `files/android-games/`, not in any Wine container: they never
 * use one, and a container's delete must not take them along. The home is a [Container] envelope
 * with a reserved id and nothing but a desktop and icon dir beneath it — the same trick as the Linux
 * runtime's settings (LinuxSettings) — so [Shortcut], the cover art, rename and remove all work on
 * it unchanged. [ContainerManager.getContainerById] hands it out for [CONTAINER_ID]; it is never in
 * [ContainerManager.getContainers], so no container screen offers to edit, back up or delete it.
 */
object AndroidGames {
    private const val TAG = "AndroidGames"

    /** Never a real container's id (those count up from 1); the Linux settings are -7. */
    const val CONTAINER_ID = -8
    const val DIR = "android-games"
    /** What the "Container" sort and the properties sheet call the home. */
    const val NAME = "Android"
    /** Written once every entry found in a Wine container has been moved to the home. */
    private const val MIGRATION_MARKER = ".migrated-from-containers"

    @JvmStatic
    fun isHome(id: Int): Boolean = id == CONTAINER_ID

    @JvmStatic
    fun isHome(container: Container?): Boolean = container != null && container.id == CONTAINER_ID

    /**
     * The home envelope. No config file is written — there is nothing to configure — so it is built
     * from the app's defaults each time; [ContainerManager] keeps one per instance.
     */
    @JvmStatic
    fun homeContainer(context: Context, manager: ContainerManager): Container {
        val root = File(context.filesDir, DIR)
        root.mkdirs()
        val container = Container(CONTAINER_ID, manager)
        container.rootDir = root
        try {
            val data = JSONObject()
            Container.checkObsoleteOrMissingProperties(data)
            data.put("name", NAME)
            container.loadData(data)
        } catch (e: Exception) {
            Log.w(TAG, "could not load defaults into the Android games home", e)
        }
        container.name = NAME
        return container
    }

    @Volatile private var migrationChecked = false
    private val migrationLock = Any()

    /**
     * Moves Android entries written by the first build of this feature — which put them in whichever
     * container the "+" flow had picked — into the home, with their icons and covers. Runs from the
     * first [ContainerManager.loadShortcuts] of the process, before anything is listed, so no screen
     * ever shows an entry in its old place. Idempotent: a marker file ends it for good once a pass
     * moves everything; a pass with a failure leaves no marker and the next app start tries again.
     */
    @JvmStatic
    fun migrateOnce(home: Container, containers: List<Container>) {
        if (migrationChecked) return
        // Other threads' loads wait here until the pass is done, so none of them lists an entry
        // halfway through its move.
        synchronized(migrationLock) {
            if (migrationChecked) return
            try {
                val marker = File(home.rootDir, MIGRATION_MARKER)
                if (marker.isFile) return
                var moved = 0
                var failed = 0
                var scanned = 0
                for (c in containers) {
                    if (isHome(c)) continue
                    val files = c.desktopDir.listFiles { f -> f.isFile && f.name.endsWith(".desktop") } ?: continue
                    scanned++
                    for (f in files) {
                        val text = runCatching { FileUtils.readString(f) }.getOrNull() ?: continue
                        if (AndroidGameEntry.packageOf(text) == null) continue
                        if (moveEntry(c, home, f, text)) moved++ else failed++
                    }
                }
                // No marker from a pass that saw no container at all (the list can be empty before
                // setup finishes): there would be nothing it had actually checked.
                if (failed == 0 && scanned > 0) FileUtils.writeString(marker, "moved=$moved\n")
                if (moved > 0 || failed > 0) {
                    Log.i(TAG, "migration: moved $moved Android entr${if (moved == 1) "y" else "ies"} out of containers, $failed failed")
                }
            } finally {
                migrationChecked = true
            }
        }
    }

    private fun copy(src: File, dst: File): Boolean = try {
        dst.parentFile?.mkdirs()
        src.copyTo(dst, overwrite = true)
        true
    } catch (e: Exception) {
        Log.w(TAG, "could not copy $src to $dst", e)
        false
    }

    /**
     * One entry from [from]'s desktop dir into [home]'s, under a free name (a clash gets " (2)",
     * " (3)"…). The icon PNGs and the cover follow and the entry is repointed at them; the originals
     * are deleted only after the new entry is written.
     */
    private fun moveEntry(from: Container, home: Container, file: File, text: String): Boolean {
        val destDir = home.desktopDir
        if (!destDir.isDirectory && !destDir.mkdirs()) return false
        val oldBase = file.name.removeSuffix(".desktop")
        var base = oldBase
        var n = 2
        while (File(destDir, "$base.desktop").exists()) base = "$oldBase ($n)".also { n++ }

        val movedIcons = ArrayList<File>()
        var newIcon: String? = null
        AndroidGameEntry.iconOf(text)?.let { icon ->
            for (size in intArrayOf(64, 48, 32, 16)) {
                val src = File(from.getIconsDir(size), "$icon.png")
                if (src.isFile && copy(src, File(home.getIconsDir(size), "$base.png"))) {
                    movedIcons += src
                    newIcon = base
                }
            }
        }
        var oldCover: File? = null
        var newCover: String? = null
        AndroidGameEntry.extraOf(text, "customCoverArtPath")?.let { path ->
            val src = File(path)
            val dst = File(home.rootDir, "app_data/cover_arts/$base.png")
            if (src.isFile && copy(src, dst)) {
                oldCover = src
                newCover = dst.path
            }
        }
        val target = File(destDir, "$base.desktop")
        if (!FileUtils.writeString(target, AndroidGameEntry.retarget(text, newIcon, newCover))) {
            Log.w(TAG, "could not write $target")
            return false
        }
        file.delete()
        movedIcons.forEach { it.delete() }
        // Only a cover that lived in the source container is ours to delete.
        oldCover?.takeIf { it.path.startsWith(from.rootDir.path) }?.delete()
        Log.i(TAG, "moved '${file.name}' from container ${from.id} to the Android games home as '$base'")
        return true
    }

    /** Portrait 2:3 tile the Games card crops to, the app icon centred on it. */
    private const val TILE_W = 360
    private const val TILE_H = 540
    private const val TILE_ICON = 216
    private const val TILE_BG = 0xFF1B1B1B.toInt()

    data class InstalledApp(
        val packageName: String,
        val label: String,
        /** Launcher activity class, kept only as a fallback for the launch. */
        val activity: String,
        val isGame: Boolean,
    )

    enum class LaunchResult { STARTED, NOT_INSTALLED, FAILED }

    /**
     * One shortcut an app offers, that can be added as its own Android game. [shortcutId] is the id of a
     * static shortcut (null for one a "create shortcut" screen made). [intentUri] is the intent to start,
     * as a URI, already limited to [packageName] (see [safeIntent]).
     */
    data class ShortcutPick(
        val packageName: String,
        val label: String,
        val shortcutId: String?,
        val intentUri: String,
        /** The shortcut's icon resource inside the app, or 0. */
        val iconRes: Int = 0,
        /** The icon a "create shortcut" screen handed back, if any. */
        val icon: Bitmap? = null,
    ) {
        val key: String get() = AndroidGameEntry.shortcutKey(packageName, shortcutId, intentUri)
    }

    /** A "create shortcut" screen an app offers: its activity, and the label Android gives that activity (may be blank). */
    data class CreateActivity(val component: ComponentName, val label: String)

    /** An app that has static shortcuts and/or "create shortcut" screens, for the Shortcuts tab. */
    data class ShortcutApp(
        val packageName: String,
        val label: String,
        val activity: String,
        val shortcuts: List<ShortcutPick>,
        val createActivities: List<CreateActivity>,
    )

    fun packageOf(shortcut: Shortcut?): String? {
        if (shortcut == null) return null
        val pkg = shortcut.getExtra(AndroidGameEntry.EXTRA_PACKAGE)
        return pkg.takeIf { AndroidGameEntry.isAndroid(shortcut.getExtra("storeSource"), it) }
    }

    fun isAndroidEntry(shortcut: Shortcut?): Boolean = packageOf(shortcut) != null

    /**
     * Packages added as whole apps, for the Games and All apps "Already added" rows. An app's shortcut
     * added as its own game does not count: the app itself is still open to be added.
     */
    fun addedPackages(shortcuts: List<Shortcut>): Set<String> = shortcuts.mapNotNullTo(HashSet()) { s ->
        packageOf(s)?.takeIf { s.getExtra(AndroidGameEntry.EXTRA_INTENT).isEmpty() }
    }

    /** The [ShortcutPick.key]s already added, for the Shortcuts tab's "Already added" rows. */
    fun addedShortcutKeys(shortcuts: List<Shortcut>): Set<String> = shortcuts.mapNotNullTo(HashSet()) { s ->
        val pkg = packageOf(s) ?: return@mapNotNullTo null
        val uri = s.getExtra(AndroidGameEntry.EXTRA_INTENT)
        if (uri.isEmpty()) null else AndroidGameEntry.shortcutKey(pkg, s.getExtra(AndroidGameEntry.EXTRA_SHORTCUT_ID), uri)
    }

    /**
     * Every app with a launcher entry (phone launcher, or TV launcher for apps that only have that),
     * minus Bannerlator itself, sorted by label. Blocking — PackageManager calls; run off main.
     * No QUERY_ALL_PACKAGES: the manifest's <queries> MAIN/LAUNCHER intent is what makes these
     * visible on API 30+ targets (the current targetSdk, 28, sees them anyway).
     */
    fun listInstalledApps(context: Context): List<InstalledApp> {
        val pm = context.packageManager
        val self = context.packageName
        val found = LinkedHashMap<String, InstalledApp>()
        for (category in arrayOf(Intent.CATEGORY_LAUNCHER, Intent.CATEGORY_LEANBACK_LAUNCHER)) {
            val query = Intent(Intent.ACTION_MAIN).addCategory(category)
            val infos = runCatching { pm.queryIntentActivities(query, 0) }.getOrDefault(emptyList())
            for (ri in infos) {
                val ai = ri.activityInfo ?: continue
                val pkg = ai.packageName ?: continue
                if (pkg == self || pkg in found) continue
                val label = runCatching { ri.loadLabel(pm)?.toString() }.getOrNull()?.trim().orEmpty()
                found[pkg] = InstalledApp(pkg, label.ifEmpty { pkg }, ai.name, isGame(ai.applicationInfo))
            }
        }
        return found.values.sortedWith(compareBy(String.CASE_INSENSITIVE_ORDER) { it.label })
    }

    /** What Android itself marks as a game: the Play category, or the older isGame manifest flag. */
    @Suppress("DEPRECATION")
    fun isGame(app: ApplicationInfo?): Boolean {
        if (app == null) return false
        return app.category == ApplicationInfo.CATEGORY_GAME || (app.flags and ApplicationInfo.FLAG_IS_GAME) != 0
    }

    // Icons for the picker rows; a few dozen at 96px is well under this.
    private val iconCache = object : LruCache<String, Bitmap>(8 * 1024 * 1024) {
        override fun sizeOf(key: String, value: Bitmap): Int = value.byteCount
    }

    /** The app's icon as a [sizePx] square bitmap, cached. Blocking; null when the app is gone. */
    fun iconBitmap(context: Context, pkg: String, sizePx: Int): Bitmap? {
        val key = "$pkg@$sizePx"
        iconCache.get(key)?.let { return it }
        val drawable = try {
            context.packageManager.getApplicationIcon(pkg)
        } catch (_: PackageManager.NameNotFoundException) {
            return null
        }
        val bmp = runCatching { drawable.toBitmap(sizePx, sizePx, Bitmap.Config.ARGB_8888) }.getOrNull() ?: return null
        iconCache.put(key, bmp)
        return bmp
    }

    internal fun portraitTile(context: Context, pkg: String): Bitmap? {
        val icon = iconBitmap(context, pkg, TILE_ICON) ?: return null
        return portraitTileFrom(icon)
    }

    /** The same portrait tile, with [icon] (a shortcut's own picture, whatever its size) centred on it. */
    internal fun portraitTileFrom(icon: Bitmap): Bitmap {
        val tile = Bitmap.createBitmap(TILE_W, TILE_H, Bitmap.Config.ARGB_8888)
        val canvas = Canvas(tile)
        canvas.drawColor(TILE_BG)
        val left = (TILE_W - TILE_ICON) / 2
        val top = (TILE_H - TILE_ICON) / 2
        canvas.drawBitmap(icon, null, Rect(left, top, left + TILE_ICON, top + TILE_ICON), null)
        return tile
    }

    /** A drawable out of [pkg]'s own resources as a [sizePx] bitmap, or null. Blocking. */
    private fun resourceBitmap(context: Context, pkg: String, resId: Int, sizePx: Int): Bitmap? {
        if (resId == 0) return null
        return runCatching {
            context.packageManager.getResourcesForApplication(pkg).getDrawable(resId, null)
                .toBitmap(sizePx, sizePx, Bitmap.Config.ARGB_8888)
        }.getOrNull()
    }

    /** A shortcut's icon for a picker row: its own picture, else its icon resource. Null if it has neither. */
    fun shortcutIconBitmap(context: Context, pick: ShortcutPick, sizePx: Int): Bitmap? {
        pick.icon?.let { return it }
        if (pick.iconRes == 0) return null
        val key = "shortcut:${pick.key}@$sizePx"
        iconCache.get(key)?.let { return it }
        val bmp = resourceBitmap(context, pick.packageName, pick.iconRes, sizePx) ?: return null
        iconCache.put(key, bmp)
        return bmp
    }

    private const val ANDROID_NS = "http://schemas.android.com/apk/res/android"
    /** The launcher activity's meta-data naming the XML of an app's static shortcuts. */
    private const val META_SHORTCUTS = "android.app.shortcuts"

    /**
     * The apps the Shortcuts tab lists: every app Android marks as a game ([isGame], the same filter as
     * the Games tab) that has static shortcuts or a "create shortcut" screen. Blocking - run off main.
     */
    fun listShortcutApps(context: Context): List<ShortcutApp> {
        val pm = context.packageManager
        val creates = HashMap<String, MutableList<CreateActivity>>()
        for (ri in runCatching { pm.queryIntentActivities(Intent(Intent.ACTION_CREATE_SHORTCUT), 0) }.getOrDefault(emptyList())) {
            val ai = ri.activityInfo ?: continue
            val label = ri.loadLabel(pm)?.toString()?.trim().orEmpty()
            creates.getOrPut(ai.packageName) { ArrayList() }.add(CreateActivity(ComponentName(ai.packageName, ai.name), label))
        }
        val out = ArrayList<ShortcutApp>()
        for (app in listInstalledApps(context)) {
            if (!app.isGame) continue
            val statics = readStaticShortcuts(context, app)
            val made = creates[app.packageName].orEmpty().distinct()
            if (statics.isEmpty() && made.isEmpty()) continue
            out += ShortcutApp(app.packageName, app.label, app.activity, statics, made)
        }
        return out
    }

    /**
     * The static shortcuts an app declares for its launcher activity: its `android.app.shortcuts` XML,
     * enabled ones only, each with the intent it starts. Empty when there are none or they can't be read.
     */
    private fun readStaticShortcuts(context: Context, app: InstalledApp): List<ShortcutPick> {
        val pkg = app.packageName
        try {
            val pm = context.packageManager
            val info = pm.getActivityInfo(ComponentName(pkg, app.activity), PackageManager.GET_META_DATA)
            val resId = info.metaData?.getInt(META_SHORTCUTS, 0) ?: 0
            if (resId == 0) return emptyList()
            val res = pm.getResourcesForApplication(pkg)
            val parser = res.getXml(resId)
            try {
                return parseShortcuts(parser, res, pkg, context.packageName).filter { canOpen(context, it.intentUri, pkg) }
            } finally {
                parser.close()
            }
        } catch (e: Exception) {
            Log.w(TAG, "could not read the shortcuts of $pkg", e)
            return emptyList()
        }
    }

    private fun parseShortcuts(parser: XmlResourceParser, res: Resources, pkg: String, ownPackage: String): List<ShortcutPick> {
        val out = ArrayList<ShortcutPick>()
        var id: String? = null
        var label = ""
        var enabled = true
        var iconRes = 0
        val intents = ArrayList<StaticIntentSpec>()
        // The <intent> being read: its <category> and <extra> children go to it, and it is kept when it ends.
        var inIntent = false
        var curIntent: StaticIntentSpec? = null
        val curCategories = ArrayList<String>()
        var curExtras = Bundle()
        var event = parser.eventType
        while (event != XmlPullParser.END_DOCUMENT) {
            if (event == XmlPullParser.START_TAG) {
                when (parser.name) {
                    "shortcut" -> {
                        id = parser.getAttributeValue(ANDROID_NS, "shortcutId")
                        label = textAttr(parser, res, "shortcutShortLabel").ifEmpty { textAttr(parser, res, "shortcutLongLabel") }
                        enabled = parser.getAttributeBooleanValue(ANDROID_NS, "enabled", true)
                        iconRes = parser.getAttributeResourceValue(ANDROID_NS, "icon", 0)
                        intents.clear()
                    }
                    "intent" -> {
                        inIntent = true
                        curIntent = intentSpec(parser)
                        curCategories.clear()
                        curExtras = Bundle()
                    }
                    // A <categories> element of a shortcut is a different tag, and is not read.
                    "category" -> if (inIntent) parser.getAttributeValue(ANDROID_NS, "name")?.let { curCategories += it }
                    "extra" -> if (inIntent) {
                        // One bad extra is skipped; the rest of the shortcut and the others still count.
                        try {
                            res.parseBundleExtra("extra", parser, curExtras)
                        } catch (e: Exception) {
                            Log.w(TAG, "skipped a bad <extra> in a shortcut of $pkg", e)
                        }
                    }
                }
            } else if (event == XmlPullParser.END_TAG && parser.name == "intent") {
                curIntent?.let { intents += it.copy(categories = curCategories.toList(), extras = curExtras) }
                curIntent = null
                inIntent = false
            } else if (event == XmlPullParser.END_TAG && parser.name == "shortcut") {
                val sid = id
                val spec = pickStaticIntent(intents, pkg)
                val intent = spec?.let { staticIntent(it, pkg) }
                val stored = intent?.let { withoutOwnGrants(it, ownPackage) }
                if (enabled && !sid.isNullOrEmpty() && stored != null) {
                    out += ShortcutPick(pkg, label.ifEmpty { sid }, sid, stored.toUri(Intent.URI_INTENT_SCHEME), iconRes)
                }
                id = null
                intents.clear()
            }
            event = parser.next()
        }
        // Two shortcuts with the same id in the XML are one row: the later one wins, as in the picker.
        return latestByKey(out) { it.key }
    }

    /**
     * One `<intent>` element of a static shortcut, as plain data. [categories] are its `<category>` names,
     * [extras] its `<extra>` values (typed: String, boolean, int, long, float), both empty or null when it has none.
     */
    internal data class StaticIntentSpec(
        val action: String?,
        val targetPackage: String?,
        val targetClass: String?,
        val data: String?,
        val categories: List<String> = emptyList(),
        val extras: Bundle? = null,
    )

    /**
     * The `<intent>` a static shortcut is shown with. Android launches a shortcut's intents as a stack and
     * the LAST one is the one on top, so only that one is considered. Null when there are none, or when it
     * names another app (the earlier ones are not tried instead). Pure, so it runs on the plain JVM.
     */
    internal fun pickStaticIntent(intents: List<StaticIntentSpec>, pkg: String): StaticIntentSpec? {
        val last = intents.lastOrNull() ?: return null
        val target = last.targetPackage
        if (!target.isNullOrEmpty() && target != pkg) return null
        return last
    }

    private fun intentSpec(parser: XmlResourceParser): StaticIntentSpec = StaticIntentSpec(
        action = parser.getAttributeValue(ANDROID_NS, "action"),
        targetPackage = parser.getAttributeValue(ANDROID_NS, "targetPackage"),
        targetClass = parser.getAttributeValue(ANDROID_NS, "targetClass"),
        data = parser.getAttributeValue(ANDROID_NS, "data"),
    )

    /** The Intent a chosen static `<intent>` starts, limited to [pkg]. */
    private fun staticIntent(spec: StaticIntentSpec, pkg: String): Intent {
        val intent = Intent()
        spec.action?.let { intent.action = it }
        val cls = spec.targetClass
        if (!cls.isNullOrEmpty()) {
            intent.component = ComponentName(pkg, if (cls.startsWith(".")) pkg + cls else cls)
        } else {
            intent.setPackage(pkg)
        }
        spec.data?.let { intent.data = Uri.parse(it) }
        spec.categories.forEach { intent.addCategory(it) }
        spec.extras?.let { intent.putExtras(it) }
        return intent
    }

    /** The label of a shortcut attribute: a string resource of the app, or the text itself. */
    private fun textAttr(parser: XmlResourceParser, res: Resources, name: String): String {
        val ref = parser.getAttributeResourceValue(ANDROID_NS, name, 0)
        if (ref != 0) return runCatching { res.getString(ref) }.getOrDefault("").trim()
        return parser.getAttributeValue(ANDROID_NS, name).orEmpty().trim()
    }

    /**
     * The shortcut a "create shortcut" screen returned, or null when the result holds none Bannerlator can
     * use (no intent, one that starts another app or that Bannerlator can't start, or extras that can't be
     * read). Blocking - run off main.
     */
    fun shortcutFromCreateResult(context: Context, pkg: String, data: Intent): ShortcutPick? = try {
        readCreateResult(context, pkg, data)
    } catch (e: Exception) {
        // Everything in [data] was written by the other app: unpacking a class of its own that
        // Bannerlator doesn't have throws.
        Log.w(TAG, "could not read the shortcut $pkg returned", e)
        null
    }

    private fun readCreateResult(context: Context, pkg: String, data: Intent): ShortcutPick? {
        @Suppress("DEPRECATION")
        val target = data.getParcelableExtra<Intent>(Intent.EXTRA_SHORTCUT_INTENT) ?: return null
        if (target.selector != null) return null
        val targetPkg = target.component?.packageName ?: target.getPackage()
        if (targetPkg != null && targetPkg != pkg) return null
        if (targetPkg == null) target.setPackage(pkg)
        val stored = withoutOwnGrants(target, context.packageName) ?: return null
        val uri = stored.toUri(Intent.URI_INTENT_SCHEME)
        if (!canOpen(context, uri, pkg)) return null
        val name = data.getStringExtra(Intent.EXTRA_SHORTCUT_NAME)?.trim().orEmpty()
        @Suppress("DEPRECATION")
        var icon: Bitmap? = data.getParcelableExtra<Bitmap>(Intent.EXTRA_SHORTCUT_ICON)
        if (icon == null) {
            @Suppress("DEPRECATION")
            val iconRes = data.getParcelableExtra<Intent.ShortcutIconResource>(Intent.EXTRA_SHORTCUT_ICON_RESOURCE)
            if (iconRes != null) icon = resourceBitmapByName(context, iconRes.packageName, iconRes.resourceName, TILE_ICON)
        }
        return ShortcutPick(pkg, name.ifEmpty { "Shortcut" }, null, uri, 0, icon)
    }

    /** A drawable named in another app's resources (drawable or mipmap), as a [sizePx] bitmap, or null. */
    private fun resourceBitmapByName(context: Context, pkg: String, name: String, sizePx: Int): Bitmap? {
        val res = runCatching { context.packageManager.getResourcesForApplication(pkg) }.getOrNull() ?: return null
        val id = res.getIdentifier(name, "drawable", pkg).takeIf { it != 0 }
            ?: res.getIdentifier(name, "mipmap", pkg).takeIf { it != 0 }
            ?: return null
        return resourceBitmap(context, pkg, id, sizePx)
    }

    /**
     * Writes the Games-list entry for [app] into [container]'s desktop dir — the home, see
     * [homeContainer] — with the app's icon as the card art (Icon= PNG) and the cover. A name
     * already taken gets " (Android)" so an existing entry is never overwritten. Blocking.
     * Returns the new `.desktop`, or null if it could not be written.
     */
    fun addToShortcuts(context: Context, container: Container, app: InstalledApp): File? =
        writeEntry(container, app.label, app.packageName, app.activity, portraitTile(context, app.packageName), null, null)

    /**
     * Writes the Games-list entry for one [pick] (a shortcut of an app) into the home, the same way as
     * [addToShortcuts]: its own name (the shortcut's label), its own file, and its icon as the tile.
     * Blocking. Returns the new `.desktop`, or null if it could not be written.
     */
    fun addShortcut(context: Context, container: Container, pick: ShortcutPick): File? {
        val icon = pick.icon ?: resourceBitmap(context, pick.packageName, pick.iconRes, TILE_ICON)
        val tile = icon?.let { portraitTileFrom(it) } ?: portraitTile(context, pick.packageName)
        return writeEntry(container, pick.label, pick.packageName, null, tile, pick.intentUri, pick.shortcutId)
    }

    private fun writeEntry(
        container: Container,
        name: String,
        pkg: String,
        activity: String?,
        tile: Bitmap?,
        intentUri: String?,
        shortcutId: String?,
    ): File? {
        val desktopDir = container.desktopDir
        if (!desktopDir.isDirectory && !desktopDir.mkdirs()) {
            Log.w(TAG, "cannot create $desktopDir")
            return null
        }
        val wanted = AndroidGameEntry.safeName(name, pkg)
        var base = wanted
        if (File(desktopDir, "$base.desktop").exists()) base = "$wanted (Android)"
        var n = 2
        while (File(desktopDir, "$base.desktop").exists()) base = "$wanted (Android $n)".also { n++ }

        var iconName: String? = null
        if (tile != null) {
            val iconsDir = container.getIconsDir(64)
            if (iconsDir != null && (iconsDir.isDirectory || iconsDir.mkdirs()) &&
                FileUtils.saveBitmapToFile(tile, File(iconsDir, "$base.png"))
            ) iconName = base
        }
        val file = File(desktopDir, "$base.desktop")
        val text = AndroidGameEntry.desktopEntry(
            name, pkg, activity, iconName, System.currentTimeMillis(), intentUri, shortcutId,
        )
        if (!FileUtils.writeString(file, text)) {
            Log.w(TAG, "could not write $file")
            return null
        }
        if (tile != null) {
            try { Shortcut(container, file).saveCustomCoverArt(tile) } catch (e: Exception) { Log.w(TAG, "cover for $base", e) }
        }
        Log.i(TAG, "added $pkg as '$base' in container ${container.id}")
        return file
    }

    /**
     * Drops a removed entry's tile and cover from the home. Nothing else uses them, and a re-add of
     * the same app under the same name writes fresh ones. Only files inside the home are touched.
     */
    fun deleteArt(shortcut: Shortcut) {
        val home = shortcut.container ?: return
        if (!isHome(home)) return
        val root = home.rootDir?.path ?: return
        shortcut.iconFile?.takeIf { it.isFile && it.path.startsWith(root) }?.let {
            it.delete()
            // What a custom cover replaced is kept beside the icon; nothing else uses it.
            Shortcut.originalOf(it).delete()
        }
        shortcut.customCoverArtPath?.takeIf { it.startsWith(root) }?.let {
            File(it).delete()
            Shortcut.originalOf(File(it)).delete()
        }
    }

    fun isInstalled(context: Context, pkg: String): Boolean = try {
        context.packageManager.getApplicationInfo(pkg, 0)
        true
    } catch (_: PackageManager.NameNotFoundException) {
        false
    }

    /**
     * The intent that opens the game as Android would from its own launcher icon: the package's
     * launch intent, the TV one for TV-only apps, else the activity recorded when it was added.
     * Null when the app is gone or has no way in.
     */
    fun launchIntent(context: Context, shortcut: Shortcut): Intent? {
        val pkg = packageOf(shortcut) ?: return null
        if (!isInstalled(context, pkg)) return null
        val uri = shortcut.getExtra(AndroidGameEntry.EXTRA_INTENT)
        if (uri.isNotEmpty()) return safeIntent(uri, pkg, context.packageName)
        val pm = context.packageManager
        return pm.getLaunchIntentForPackage(pkg)
            ?: pm.getLeanbackLaunchIntentForPackage(pkg)
            ?: shortcut.getExtra(AndroidGameEntry.EXTRA_ACTIVITY).takeIf { it.isNotEmpty() }?.let {
                Intent(Intent.ACTION_MAIN).addCategory(Intent.CATEGORY_LAUNCHER).setClassName(pkg, it)
            }
    }

    /**
     * A shortcut's stored intent, but only if it starts [pkg]: an intent naming another package, or
     * one with a selector, is refused. An intent that names no package is limited to [pkg]. Also
     * refused, or stripped of grants, by [withoutOwnGrants] ([ownPackage] is Bannerlator's own package).
     */
    internal fun safeIntent(uri: String, pkg: String, ownPackage: String): Intent? {
        val intent = runCatching { Intent.parseUri(uri, Intent.URI_INTENT_SCHEME) }.getOrNull() ?: return null
        if (intent.selector != null) return null
        val target = intent.component?.packageName ?: intent.getPackage()
        if (target == null) intent.setPackage(pkg) else if (target != pkg) return null
        return withoutOwnGrants(intent, ownPackage)
    }

    /**
     * True when [launch] can really start the stored intent [uri] of a shortcut of [pkg]: it resolves, the way
     * startActivity resolves it, to an activity Bannerlator may start ([mayStart]). Android starts an app's own
     * shortcuts with more rights than another app has. A disabled activity does not resolve at all. Blocking.
     */
    private fun canOpen(context: Context, uri: String, pkg: String): Boolean {
        val intent = safeIntent(uri, pkg, context.packageName) ?: return false
        return runCatching {
            context.packageManager.queryIntentActivities(intent, PackageManager.MATCH_DEFAULT_ONLY).any { ri ->
                val ai = ri.activityInfo
                ai != null && mayStart(ai.exported, ai.permission) {
                    context.checkSelfPermission(it) == PackageManager.PERMISSION_GRANTED
                }
            }
        }.getOrDefault(false)
    }

    /** Another app's activity can be started when it is exported and any permission it asks for is [held]. Pure. */
    internal fun mayStart(exported: Boolean, permission: String?, held: (String) -> Boolean): Boolean =
        exported && (permission.isNullOrEmpty() || held(permission))

    /** The four flags that let the receiver of an intent use the URIs in it: read, write, persistable, prefix. */
    private const val GRANT_FLAGS = 0x1 or 0x2 or 0x40 or 0x80

    /** [flags] with the four URI grant flags cleared. Other flags are kept. Pure, so it runs on the plain JVM. */
    internal fun clearGrantFlags(flags: Int): Int = flags and GRANT_FLAGS.inv()

    /**
     * True when [data] is a content:// URI of Bannerlator's own providers, i.e. its authority is
     * [ownPackage] or starts with "[ownPackage].". The authority may carry a "userId@" prefix. The scheme
     * and the authority compare case-insensitively. Pure, so it runs on the plain JVM.
     */
    internal fun isOwnProviderUri(data: String?, ownPackage: String): Boolean {
        if (data.isNullOrEmpty() || ownPackage.isEmpty()) return false
        val colon = data.indexOf(':')
        if (colon < 0 || !data.substring(0, colon).equals("content", ignoreCase = true)) return false
        val authority = data.substring(colon + 1).removePrefix("//")
            .substringBefore('/').substringBefore('?').substringBefore('#')
            .substringAfterLast('@').lowercase()
        val own = ownPackage.lowercase()
        return authority == own || authority.startsWith("$own.")
    }

    /**
     * [intent] made safe to store or start: its URI grant flags are cleared. Null when its data is one of
     * Bannerlator's own providers, which an untrusted app must not be handed. Called from Java too
     * (ShortcutBroadcastReceiver), hence @JvmStatic.
     */
    @JvmStatic
    fun withoutOwnGrants(intent: Intent, ownPackage: String): Intent? {
        if (isOwnProviderUri(intent.dataString, ownPackage)) return null
        intent.flags = clearGrantFlags(intent.flags)
        return intent
    }

    /**
     * [items] with one item per key. A repeated key keeps the place of its first item and the latest item
     * (so a re-picked shortcut takes its newest name). Pure.
     */
    internal fun <T> latestByKey(items: List<T>, key: (T) -> String): List<T> {
        val byKey = LinkedHashMap<String, T>()
        for (item in items) byKey[key(item)] = item
        return byKey.values.toList()
    }

    /** Starts the game as its own task. Bannerlator stays where it is, in the background. */
    fun launch(context: Context, shortcut: Shortcut): LaunchResult {
        val pkg = packageOf(shortcut) ?: return LaunchResult.FAILED
        if (!isInstalled(context, pkg)) return LaunchResult.NOT_INSTALLED
        val intent = launchIntent(context, shortcut) ?: return LaunchResult.FAILED
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        return try {
            context.startActivity(intent)
            LaunchResult.STARTED
        } catch (e: ActivityNotFoundException) {
            Log.w(TAG, "no activity for $pkg", e)
            LaunchResult.FAILED
        } catch (e: SecurityException) {
            Log.w(TAG, "not allowed to start $pkg", e)
            LaunchResult.FAILED
        } catch (e: RuntimeException) {
            // E.g. FileUriExposedException for a file:// data URI: never a crash of Bannerlator.
            Log.w(TAG, "could not start $pkg", e)
            LaunchResult.FAILED
        }
    }

    /** The one-line message for a launch that did not start, or null when it did. */
    fun failureMessage(shortcut: Shortcut, result: LaunchResult): String? = when (result) {
        LaunchResult.STARTED -> null
        LaunchResult.NOT_INSTALLED -> "${shortcut.name} isn't installed anymore"
        LaunchResult.FAILED -> "Couldn't open ${shortcut.name}"
    }
}
