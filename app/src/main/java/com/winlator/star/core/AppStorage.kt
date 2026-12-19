package com.winlator.star.core

import android.app.usage.StorageStatsManager
import android.content.Context
import android.os.Process
import android.os.StatFs
import android.os.storage.StorageManager
import android.system.Os
import android.system.OsConstants
import com.winlator.star.contents.AdrenotoolsManager
import com.winlator.star.contents.ContentProfile
import com.winlator.star.contents.ContentsManager
import com.winlator.star.store.SteamLibraryLocations
import com.winlator.star.store.download.DownloadEntry
import com.winlator.star.store.download.DownloadRegistry
import com.winlator.star.store.download.Store
import com.winlator.star.store.xbox.XboxInstallState
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.util.Locale

/**
 * What Bannerlator keeps on the device, measured the way Android counts it (blocks on disk, a hard-linked file once,
 * links never followed), sorted into the parts a player can act on: games, containers and their caches, Wine layers,
 * components, the base system, caches, and the game folders outside the app.
 *
 * The total at the top is Android's own number for the app (StorageStatsManager: app + data); the parts are walked.
 * Sizes are in bytes and shown in decimal GB, so the total matches Settings › Apps.
 */
object AppStorage {

    /** The overview's parts, in the bar's order. */
    enum class Kind { GAMES, CONTAINERS, WINE, COMPONENTS, SYSTEM, CACHES, APP }

    /** What a row can do. */
    sealed class Op {
        /** Empty the folder, keep it (caches: they fill again). */
        data class Clear(val dirs: List<String>) : Op()
        /** Delete the files or folders (a leftover download, one cache folder). */
        data class Delete(val paths: List<String>) : Op()
        /** Remove an installed Wine layer or component through the contents manager. */
        data class RemoveContent(val entryName: String) : Op()
        data class RemoveDriver(val id: String) : Op()
        data class UninstallXbox(val id: String) : Op()
        /** The store's own uninstall (records, manifest and shortcuts go with the files). */
        data class UninstallStore(val key: String) : Op()
        /** A game folder no store knows: the folder and the shortcuts that start an exe inside it. */
        data class DeleteGameFolder(val dir: String) : Op()
        /** Move an installed Steam game between internal storage, the SD card and library folders. */
        data class MoveSteam(val appId: Int) : Op()
    }

    class Item(
        val key: String,
        val title: String,
        val sub: String,
        val bytes: Long,
        /** Heading of the run of rows it belongs to. */
        val group: String,
        val kind: Kind?,
        val dir: String?,
        val inUse: Boolean = false,
        val notUsed: Boolean = false,
        val rebuilds: Boolean = false,
        val leftover: Boolean = false,
        val keep: Boolean = false,
        val ops: List<Op> = emptyList(),
        /** Offered in Free up space; [suggestOn] = ticked at first (safe to remove). */
        val suggest: Boolean = false,
        val suggestOn: Boolean = false,
        /** The game it belongs to, for By game (a normalised name). */
        val game: String? = null,
        val gameTitle: String? = null,
    )

    class Volume(val label: String, val removable: Boolean, val total: Long, val free: Long, val ours: Long)

    class Result(
        val time: Long,
        /** Android's number for the app (app + data), or the walked sum when Android does not tell. */
        val androidTotal: Long,
        val inside: List<Item>,
        val folders: List<Item>,
        val volumes: List<Volume>,
    ) {
        fun kindBytes(k: Kind): Long = inside.filter { it.kind == k }.sumOf { it.bytes }
        val foldersTotal: Long get() = folders.sumOf { it.bytes }
    }

    // ───────────────────────────── measuring ─────────────────────────────

    /** Sums blocks on disk under a path: links are not followed, a hard-linked file counts once. */
    private class Meter(val cancelled: () -> Boolean) {
        private val inodes = HashSet<Long>()
        var files = 0L
            private set

        fun size(path: String): Long {
            val st = runCatching { Os.lstat(path) }.getOrNull() ?: return 0L
            if (OsConstants.S_ISLNK(st.st_mode)) return 0L
            if (!OsConstants.S_ISDIR(st.st_mode)) return fileBytes(st)
            var total = st.st_blocks * 512L
            val stack = ArrayDeque<String>().apply { add(path) }
            var n = 0
            while (stack.isNotEmpty()) {
                if (++n and 127 == 0 && cancelled()) break
                val d = stack.removeLast()
                val names = File(d).list() ?: continue
                for (name in names) {
                    val p = "$d/$name"
                    val s = runCatching { Os.lstat(p) }.getOrNull() ?: continue
                    when {
                        OsConstants.S_ISLNK(s.st_mode) -> Unit
                        OsConstants.S_ISDIR(s.st_mode) -> { total += s.st_blocks * 512L; stack.add(p) }
                        else -> total += fileBytes(s)
                    }
                }
            }
            return total
        }

        private fun fileBytes(st: android.system.StructStat): Long {
            files++
            if (st.st_nlink > 1) {
                val id = (st.st_dev shl 40) xor st.st_ino
                if (!inodes.add(id)) return 0L
            }
            return st.st_blocks * 512L
        }

        /** The folder's own entry (its directory blocks), without what is inside. */
        fun self(path: String): Long = runCatching { Os.lstat(path).st_blocks * 512L }.getOrDefault(0L)
    }

    /** Children of a real folder (links skipped), as (name, path, isDir). */
    private fun kids(dir: String): List<Triple<String, String, Boolean>> {
        val names = File(dir).list() ?: return emptyList()
        return names.mapNotNull { n ->
            val p = "$dir/$n"
            val st = runCatching { Os.lstat(p) }.getOrNull() ?: return@mapNotNull null
            if (OsConstants.S_ISLNK(st.st_mode)) null else Triple(n, p, OsConstants.S_ISDIR(st.st_mode))
        }
    }

    private class Bucket(var bytes: Long = 0L, val paths: MutableList<String> = mutableListOf())

    private class Buckets {
        val map = LinkedHashMap<String, Bucket>()
        fun add(key: String, bytes: Long, path: String? = null) {
            val b = map.getOrPut(key) { Bucket() }
            b.bytes += bytes
            if (path != null) b.paths += path
        }
        operator fun get(key: String): Bucket? = map[key]
    }

    /** Progress for the page: 0..1 and what is being measured. */
    fun interface Progress { fun on(fraction: Float, what: String) }

    /**
     * Measures everything. Runs for seconds to minutes (game folders on an SD card are slow to list): call it off the
     * UI thread. [partial] gets the inside-the-app result as soon as it is known, before the game folders.
     */
    fun scan(ctx: Context, progress: Progress, cancelled: () -> Boolean = { false }, partial: (Result) -> Unit = {}): Result {
        val app = ctx.applicationContext
        val meter = Meter(cancelled)
        val data = app.dataDir.absolutePath
        val files = app.filesDir.absolutePath
        val b = Buckets()
        val refs = References.read(app)

        progress.on(0.02f, "app")
        // Everything in the app's data folder, by the part it belongs to.
        for ((name, path, isDir) in kids(data)) {
            if (cancelled()) break
            when (name) {
                "files" -> walkFiles(app, meter, b, path, progress)
                "cache", "code_cache" -> if (isDir) {
                    for ((cn, cp, _) in kids(path)) b.add("cache:" + cacheGroup(cn), meter.size(cp), cp)
                    b.add("appdata", meter.self(path))
                }
                else -> b.add("appdata", meter.size(path), path)
            }
        }
        // The app's folders on shared storage (Android counts the one on the phone's storage with the app's data).
        runCatching { app.getExternalFilesDir(null)?.parentFile }.getOrNull()?.let { ext ->
            if (ext.isDirectory) b.add("external", meter.size(ext.absolutePath), ext.absolutePath)
        }
        val walkedApk = apkBytes(app)

        val inside = buildInside(app, b, refs, walkedApk)
        val walkedTotal = inside.sumOf { it.bytes }
        val android = androidBytes(app) ?: walkedTotal
        // What the walk could not place (Android counts a few things the app cannot list): one honest row.
        val rest = android - walkedTotal
        val insideAll = if (rest > 64L * 1024 * 1024) {
            inside + Item("rest", L_OTHER, "", rest, GROUP_APP, Kind.APP, null, keep = true)
        } else inside
        partial(Result(System.currentTimeMillis(), android, insideAll, emptyList(), volumes(app, android, emptyList())))

        progress.on(0.55f, "folders")
        val folders = scanFolders(app, meter, refs, progress, cancelled)
        progress.on(1f, "done")
        val res = Result(System.currentTimeMillis(), android, insideAll, folders, volumes(app, android, folders))
        save(app, res)
        return res
    }

    private fun walkFiles(app: Context, meter: Meter, b: Buckets, files: String, progress: Progress) {
        b.add("appdata", meter.self(files))
        for ((name, path, isDir) in kids(files)) {
            when {
                name == "imagefs" && isDir -> {
                    b.add("base", meter.self(path))
                    for ((iname, ipath, idir) in kids(path)) {
                        when {
                            iname == "xbox_games" && idir -> for ((g, gp, gd) in kids(ipath)) b.add(if (gd) "xbox:$g" else "base", meter.size(gp), gp)
                            iname == "steam_games" && idir -> for ((g, gp, gd) in kids(ipath)) b.add(if (gd) "steamint:$g" else "base", meter.size(gp), gp)
                            iname == "home" && idir -> for ((u, up, ud) in kids(ipath)) {
                                if (ud) { progress.on(0.2f, "container"); walkContainer(meter, b, "c:$u", up) } else b.add("base", meter.size(up))
                            }
                            else -> b.add("base", meter.size(ipath), ipath)
                        }
                    }
                }
                name == "contents" && isDir -> {
                    b.add("cnt:other", meter.self(path))
                    for ((type, tpath, tdir) in kids(path)) {
                        if (!tdir) { b.add("cnt:other", meter.size(tpath)); continue }
                        val key = if (type == "adrenotools") "drv" else "cnt:$type"
                        for ((v, vp, vd) in kids(tpath)) b.add(if (vd) "$key/$v" else "cnt:other", meter.size(vp), vp)
                    }
                }
                name == "steamfs" -> b.add("steamclient", meter.size(path), path)
                name == "neuralscale" -> b.add("npu", meter.size(path), path)
                else -> b.add("files:$name", meter.size(path), path)
            }
        }
    }

    /** One container: its caches, programs, temp files and the rest, each as its own bucket under [k]. */
    private fun walkContainer(meter: Meter, b: Buckets, k: String, root: String) {
        b.add("$k:other", meter.self(root))
        for ((name, path, isDir) in kids(root)) {
            when {
                name == ".cache" && isDir -> {
                    b.add("$k:cacheother", meter.self(path))
                    for ((cn, cp, cd) in kids(path)) when {
                        cn == "bl-shader-cache" && cd -> {
                            b.add("$k:cacheother", meter.self(cp))
                            for ((g, gp, _) in kids(cp)) b.add("$k:shader:$g", meter.size(gp), gp)
                        }
                        cn.contains("shader", true) || cn.contains("dxvk", true) || cn.contains("vkd3d", true) ->
                            b.add("$k:shadershared", meter.size(cp), cp)
                        else -> b.add("$k:cacheother", meter.size(cp), cp)
                    }
                }
                name == ".wine" && isDir -> {
                    b.add("$k:windows", meter.self(path))
                    for ((wn, wp, wd) in kids(path)) {
                        if (wn == "drive_c" && wd) walkDriveC(meter, b, k, wp) else b.add("$k:windows", meter.size(wp))
                    }
                }
                else -> b.add("$k:other", meter.size(path))
            }
        }
    }

    private fun walkDriveC(meter: Meter, b: Buckets, k: String, c: String) {
        b.add("$k:windows", meter.self(c))
        for ((n, p, d) in kids(c)) {
            val ln = n.lowercase(Locale.ROOT)
            when {
                !d -> b.add("$k:other", meter.size(p))
                ln == "windows" -> {
                    b.add("$k:windows", meter.self(p))
                    for ((wn, wp, _) in kids(p)) {
                        if (wn.equals("temp", true)) b.add("$k:temp", meter.size(wp), wp) else b.add("$k:windows", meter.size(wp))
                    }
                }
                ln == "program files" || ln == "program files (x86)" -> {
                    b.add("$k:windows", meter.self(p))
                    for ((pn, pp, pd) in kids(p)) b.add(if (pd) "$k:prog:$pn" else "$k:windows", meter.size(pp), pp)
                }
                ln == "users" -> {
                    b.add("$k:user", meter.self(p))
                    for ((_, up, ud) in kids(p)) { if (ud) walkUser(meter, b, k, up) else b.add("$k:user", meter.size(up)) }
                }
                ln == "programdata" -> {
                    b.add("$k:user", meter.self(p))
                    for ((pn, pp, _) in kids(p)) {
                        b.add(if (pn.equals("Package Cache", true)) "$k:leftover" else "$k:user", meter.size(pp), pp)
                    }
                }
                ln == "bl_installscript" -> b.add("$k:leftover", meter.size(p), p)
                else -> b.add("$k:prog:$n", meter.size(p), p)
            }
        }
    }

    private fun walkUser(meter: Meter, b: Buckets, k: String, user: String) {
        b.add("$k:user", meter.self(user))
        val local = "$user/AppData/Local"
        for ((n, p, _) in kids(user)) {
            if (!n.equals("AppData", true)) { b.add("$k:user", meter.size(p)); continue }
            b.add("$k:user", meter.self(p))
            for ((an, ap, _) in kids(p)) {
                if (!an.equals("Local", true)) { b.add("$k:user", meter.size(ap)); continue }
                b.add("$k:user", meter.self(ap))
                for ((ln, lp, ld) in kids(local)) when {
                    ln.equals("Temp", true) -> b.add("$k:temp", meter.size(lp), lp)
                    ln.equals("fex-emu", true) && ld -> {
                        b.add("$k:fex:other", meter.self(lp))
                        for ((fn, fp, fd) in kids(lp)) {
                            if (fn == "bl-cache" && fd) {
                                b.add("$k:fex:other", meter.self(fp))
                                for ((v, vp, _) in kids(fp)) b.add("$k:fex:$v", meter.size(vp), vp)
                            } else b.add("$k:fex:other", meter.size(fp), fp)
                        }
                    }
                    else -> b.add("$k:user", meter.size(lp))
                }
            }
        }
    }

    private fun cacheGroup(name: String): String = when (name) {
        "image_cache" -> "art"
        "lab_clips" -> "clips"
        "WebView", "webview_xboxlogin" -> "web"
        else -> "other"
    }

    // ───────────────────────────── naming and sorting ─────────────────────────────

    // Group headings (shown over runs of rows).
    private val GROUP_GAMES get() = L("Games inside the app")
    private val GROUP_WINE get() = L("Wine layers")
    private val GROUP_COMP get() = L("Components")
    private val GROUP_DRV get() = L("GPU drivers")
    private val GROUP_SYS get() = L("Base system and Steam")
    private val GROUP_CACHE get() = L("App caches")
    private val GROUP_APP get() = L("App itself")
    private val L_OTHER get() = L("Other app data")

    private fun buildInside(app: Context, b: Buckets, refs: References, apkBytes: Long): List<Item> {
        val out = ArrayList<Item>()
        val xbox = runCatching { XboxInstallState.all(app) }.getOrDefault(emptyList())
        val entries = installedEntries(app)

        // Games kept inside the app (Xbox, Steam to internal storage).
        for ((key, bucket) in b.map) {
            if (key.startsWith("xbox:")) {
                val id = key.removePrefix("xbox:")
                val rec = xbox.firstOrNull { it.id == id }
                val name = rec?.title ?: xboxNameFromManifest(bucket.paths.firstOrNull()) ?: id
                out += Item(key, name, "Xbox", bucket.bytes, GROUP_GAMES, Kind.GAMES, bucket.paths.firstOrNull(),
                    ops = if (rec != null) listOf(Op.UninstallXbox(id)) else listOf(Op.Delete(bucket.paths)),
                    game = norm(name), gameTitle = name)
            } else if (key.startsWith("steamint:")) {
                val dir = bucket.paths.firstOrNull()
                val e = dir?.let { d -> entries.firstOrNull { same(it.installPath, d) } }
                val name = e?.name ?: key.removePrefix("steamint:")
                out += Item(key, name, "Steam", bucket.bytes, GROUP_GAMES, Kind.GAMES, dir,
                    ops = gameOps(e, dir), game = norm(name), gameTitle = name)
            }
        }

        // Containers: one heading each, its parts under it.
        val containers = b.map.keys.filter { it.startsWith("c:") }.map { it.split(":")[1] }.distinct()
        for (u in containers) {
            val k = "c:$u"
            val name = containerName(app, u)
            val group = name
            val running = WineRunning.now()
            fun part(key: String, title: String, sub: String, kind: Kind = Kind.CONTAINERS, rebuilds: Boolean = false, keep: Boolean = false,
                     inUse: Boolean = false, ops: List<Op> = emptyList(), suggest: Boolean = false, suggestOn: Boolean = false, game: String? = null,
                     notUsed: Boolean = false) {
                val bk = b[key] ?: return
                if (bk.bytes <= 0) return
                out += Item(key, title, sub, bk.bytes, group, kind, bk.paths.firstOrNull()?.let { if (bk.paths.size == 1) it else null },
                    inUse = inUse, notUsed = notUsed, rebuilds = rebuilds, keep = keep, ops = if (running) emptyList() else ops,
                    suggest = suggest && !running, suggestOn = suggestOn, game = game?.let(::norm), gameTitle = game)
            }
            // FEX code caches, one per FEX version.
            b.map.keys.filter { it.startsWith("$k:fex:") && it != "$k:fex:other" }.sortedByDescending { b[it]!!.bytes }.forEach { fk ->
                val v = fk.removePrefix("$k:fex:")
                val used = refs.fexInUse(v)
                // The cache of a FEX no container or game picks any more is never read (it builds again if that FEX comes back).
                part(fk, L("FEX code cache · %1\$s", v.replace('_', '+').removeSuffix("-0")),
                    if (used) lastUsed(b[fk]!!.paths.firstOrNull()) else L("No container or game uses this FEX"),
                    rebuilds = used, inUse = used, notUsed = !used, ops = listOf(Op.Clear(b[fk]!!.paths)), suggest = !used, suggestOn = !used)
            }
            part("$k:fex:other", L("FEX code cache · other"), "", rebuilds = true, ops = listOf(Op.Clear(b["$k:fex:other"]?.paths.orEmpty())))
            // Shader caches, one per game.
            b.map.keys.filter { it.startsWith("$k:shader:") }.sortedByDescending { b[it]!!.bytes }.forEach { sk ->
                val folder = sk.removePrefix("$k:shader:")
                val title = shaderGameName(folder)
                // A game's cache folder is named after its shortcut's exe path: one no shortcut makes any more (the game
                // moved, the shortcut was removed) is never read again.
                val orphan = refs.shaderKeys.isNotEmpty() && folder !in refs.shaderKeys
                part(sk, L("Shader cache · %1\$s", title),
                    if (orphan) L("No game uses it") else lastUsed(b[sk]!!.paths.firstOrNull()), rebuilds = !orphan,
                    ops = listOf(Op.Clear(b[sk]!!.paths)), suggest = orphan, suggestOn = orphan, game = title, notUsed = orphan)
            }
            part("$k:shadershared", L("Shared shader cache"), L("All games"), rebuilds = true, ops = listOf(Op.Clear(b["$k:shadershared"]?.paths.orEmpty())))
            // Programs installed in the container (EA app, Vortex, games installed into Drive C).
            b.map.keys.filter { it.startsWith("$k:prog:") }.sortedByDescending { b[it]!!.bytes }.forEach { pk ->
                part(pk, pk.removePrefix("$k:prog:"), L("Program in Drive C"), ops = emptyList())
            }
            part("$k:windows", L("Windows system files"), L("Needed by Wine"), keep = true)
            part("$k:user", L("Your files and settings"), L("Saves, program data"), keep = true)
            part("$k:leftover", L("Install leftovers"), L("Installer packages and scripts"))
            part("$k:temp", L("Temp files"), "", rebuilds = true, ops = listOf(Op.Clear(b["$k:temp"]?.paths.orEmpty())), suggest = true, suggestOn = true)
            part("$k:cacheother", L("Other caches"), "", rebuilds = true, ops = listOf(Op.Clear(b["$k:cacheother"]?.paths.orEmpty())))
            part("$k:other", L("Other container files"), "", keep = true)
        }

        // Wine layers and components: in use or not, by what containers and game shortcuts name.
        val cm = runCatching { ContentsManager(app).also { it.syncContents() } }.getOrNull()
        val types = ContentProfile.ContentType.values().associateBy { it.toString() }
        for ((key, bucket) in b.map.entries.sortedByDescending { it.value.bytes }) {
            if (!key.startsWith("cnt:") || key == "cnt:other") continue
            val (type, ver) = key.removePrefix("cnt:").split("/", limit = 2).let { it[0] to it.getOrElse(1) { "" } }
            val t = types[type]
            val wine = t == ContentProfile.ContentType.CONTENT_TYPE_WINE || t == ContentProfile.ContentType.CONTENT_TYPE_PROTON
            val used = refs.contains(ver)
            val entry = t?.let { tt -> cm?.getProfiles(tt)?.firstOrNull { "${it.verName}-${it.verCode}" == ver }?.let(ContentsManager::getEntryName) }
            out += Item(key, "$type $ver", if (used) L("In use") else L("No container or game uses it"),
                bucket.bytes, if (wine) GROUP_WINE else GROUP_COMP, if (wine) Kind.WINE else Kind.COMPONENTS, bucket.paths.firstOrNull(),
                inUse = used, notUsed = !used,
                ops = if (entry != null) listOf(Op.RemoveContent(entry)) else emptyList(),
                suggest = !used && entry != null, suggestOn = !used && entry != null)
        }
        b["cnt:other"]?.takeIf { it.bytes > 0 }?.let { out += Item("cnt:other", L("Other component files"), "", it.bytes, GROUP_COMP, Kind.COMPONENTS, null, keep = true) }
        val adm = runCatching { AdrenotoolsManager(app) }.getOrNull()
        for ((key, bucket) in b.map.entries.sortedByDescending { it.value.bytes }) {
            if (!key.startsWith("drv/")) continue
            val id = key.removePrefix("drv/")
            val used = refs.contains(id)
            val bundled = runCatching { adm?.isFromResources(id) == true }.getOrDefault(false)
            val name = runCatching { adm?.getDriverName(id) }.getOrNull()?.takeIf { it.isNotBlank() } ?: id
            out += Item(key, name, if (used) L("In use") else L("No container or game uses it"), bucket.bytes, GROUP_DRV, Kind.COMPONENTS,
                bucket.paths.firstOrNull(), inUse = used, notUsed = !used,
                ops = listOf(Op.RemoveDriver(id)), suggest = !used && !bundled, suggestOn = !used && !bundled)
        }

        // The base system, the Steam client, the NPU pack, other app files.
        fun sys(key: String, title: String, sub: String, kind: Kind = Kind.SYSTEM, keep: Boolean = true) {
            val bk = b[key] ?: return
            if (bk.bytes > 0) out += Item(key, title, sub, bk.bytes, GROUP_SYS, kind, bk.paths.firstOrNull()?.takeIf { bk.paths.size == 1 }, keep = keep)
        }
        sys("base", L("Base system (ImageFS)"), L("The Linux files Wine runs on"))
        sys("steamclient", L("Steam client"), L("Steam screen"))
        sys("npu", L("NPU upscaler pack"), "")
        val otherFiles = b.map.filterKeys { it.startsWith("files:") }.values.sumOf { it.bytes } + (b["appdata"]?.bytes ?: 0L) + (b["external"]?.bytes ?: 0L)
        if (otherFiles > 0) out += Item("appfiles", L("Settings, logs and other app files"), "", otherFiles, GROUP_APP, Kind.APP, app.filesDir.absolutePath, keep = true)

        // Caches the app fills again by itself.
        fun cache(key: String, title: String) {
            val bk = b[key] ?: return
            if (bk.bytes > 0) out += Item(key, title, L("Downloads again when needed"), bk.bytes, GROUP_CACHE, Kind.CACHES, null,
                rebuilds = true, ops = listOf(Op.Clear(bk.paths)), suggest = true, suggestOn = false)
        }
        cache("cache:art", L("Cover art"))
        cache("cache:clips", L("Video clips"))
        cache("cache:web", L("Web pages"))
        cache("cache:other", L("Other cache"))

        out += Item("apk", L("Bannerlator"), L("The app and its libraries"), apkBytes, GROUP_APP, Kind.APP, null, keep = true)
        return out
    }

    private fun gameOps(e: DownloadEntry?, dir: String?): List<Op> {
        if (e != null) {
            val ops = mutableListOf<Op>(Op.UninstallStore(e.key))
            if (e.store == Store.STEAM) e.id.toIntOrNull()?.let { ops += Op.MoveSteam(it) }
            return ops
        }
        return if (dir != null) listOf(Op.DeleteGameFolder(dir)) else emptyList()
    }

    // ───────────────────────────── game folders ─────────────────────────────

    private fun scanFolders(app: Context, meter: Meter, refs: References, progress: Progress, cancelled: () -> Boolean): List<Item> {
        val roots = gameRoots(app)
        val entries = installedEntries(app)
        val out = ArrayList<Item>()
        roots.forEachIndexed { i, (label, root) ->
            if (cancelled()) return out
            progress.on(0.55f + 0.44f * i / roots.size.coerceAtLeast(1), label)
            val group = label
            for ((name, path, isDir) in kids(root.absolutePath)) {
                if (cancelled()) return out
                if (!isDir) continue
                if (name.equals("steamapps", true)) { steamapps(app, meter, path, group, entries, out); continue }
                val e = entries.firstOrNull { same(it.installPath, path) }
                val title = e?.name ?: name
                out += Item("folder:$path", title, e?.let { storeName(it) } ?: "", meter.size(path), group, null, path,
                    ops = gameOps(e, path), game = norm(title), gameTitle = title)
            }
        }
        return out
    }

    private fun steamapps(app: Context, meter: Meter, steamapps: String, group: String, entries: List<DownloadEntry>, out: MutableList<Item>) {
        val manifests = File(steamapps).listFiles { f -> f.name.startsWith("appmanifest_") && f.name.endsWith(".acf") }.orEmpty()
            .mapNotNull { f -> Acf.read(f) }
        val common = "$steamapps/common"
        for ((name, path, isDir) in kids(common)) {
            if (!isDir) continue
            val m = manifests.firstOrNull { it.installDir.equals(name, true) }
            val e = entries.firstOrNull { same(it.installPath, path) } ?: m?.let { mm -> entries.firstOrNull { it.store == Store.STEAM && it.id == mm.appId.toString() } }
            val title = e?.name ?: m?.name ?: name
            val ops = when {
                e != null -> gameOps(e, path)
                m != null -> listOf(Op.DeleteGameFolder(path), Op.MoveSteam(m.appId))
                else -> listOf(Op.DeleteGameFolder(path))
            }
            out += Item("folder:$path", title, "Steam", meter.size(path), group, null, path, ops = ops, game = norm(title), gameTitle = title)
        }
        // Downloads Steam left behind: the game is installed, nothing is downloading it.
        val downloading = "$steamapps/downloading"
        val loose = File(downloading).listFiles().orEmpty().filter { it.isFile }
        for ((name, path, isDir) in kids(downloading)) {
            if (!isDir) continue
            val id = name.toIntOrNull()
            val m = manifests.firstOrNull { it.appId == id }
            val title = m?.name ?: name
            val patches = loose.filter { it.name.startsWith("state_${name}_") }.map { it.absolutePath }
            val active = id != null && runCatching { DownloadRegistry.isActive("${Store.STEAM}:$id") }.getOrDefault(false)
            val installed = m != null && (m.stateFlags and 4) != 0 && (m.stateFlags and (2 or 256 or 512 or 1024)) == 0
            val bytes = meter.size(path) + patches.sumOf { File(it).length() }
            out += Item("dl:$path", L("Unfinished download · %1\$s", title),
                if (installed && !active) L("Already installed") else L("Download in progress or paused"), bytes, group, null, path,
                leftover = installed && !active, ops = if (active) emptyList() else listOf(Op.Delete(listOf(path) + patches)),
                suggest = installed && !active, suggestOn = installed && !active, game = norm(title), gameTitle = title)
        }
        val shader = "$steamapps/shadercache"
        if (File(shader).isDirectory) {
            val bytes = meter.size(shader)
            if (bytes > 0) out += Item("sc:$shader", L("Steam shader caches"), "", bytes, group, null, shader, rebuilds = true, ops = listOf(Op.Clear(listOf(shader))))
        }
        val workshop = "$steamapps/workshop"
        if (File(workshop).isDirectory) {
            val bytes = meter.size(workshop)
            if (bytes > 0) out += Item("ws:$workshop", L("Steam Workshop items"), "", bytes, group, null, workshop)
        }
    }

    /** Folders that hold games: Winlator/Games on each volume, Steam library folders, and where store installs went. */
    private fun gameRoots(app: Context): List<Pair<String, File>> {
        val vols = runCatching { StorageRoots.list(app) }.getOrDefault(emptyList())
        fun labelOf(f: File): String {
            val c = canon(f.absolutePath)
            val v = vols.filter { c.startsWith(canon(it.dir.absolutePath) + "/") }.maxByOrNull { canon(it.dir.absolutePath).length }
            val where = when {
                v == null -> L("Other")
                v.removable -> L("SD card")
                else -> L("Phone")
            }
            val rel = if (v == null) c else c.removePrefix(canon(v.dir.absolutePath) + "/")
            return "$where · $rel"
        }
        val found = LinkedHashMap<String, File>()
        fun addRoot(f: File) { if (f.isDirectory) found.putIfAbsent(canon(f.absolutePath), f) }
        for (v in vols) addRoot(File(v.dir, "Winlator/Games"))
        runCatching { SteamLibraryLocations.locations(app) }.getOrDefault(emptyList()).forEach { loc ->
            // A library's base is <folder>/steamapps/common: the folder that holds steamapps.
            val steamapps = loc.base.parentFile
            if (steamapps?.name.equals("steamapps", true)) steamapps?.parentFile?.let(::addRoot)
        }
        val inside = canon(app.dataDir.absolutePath)
        for (e in installedEntries(app)) {
            val p = e.installPath ?: continue
            if (canon(p).startsWith(inside)) continue
            val f = File(p)
            val root = f.parentFile?.let { parent -> if (parent.name.equals("common", true) && parent.parentFile?.name.equals("steamapps", true)) parent.parentFile?.parentFile else parent }
            root?.let(::addRoot)
        }
        // A root inside another root is measured with it.
        val keys = found.keys.toList()
        return found.filterKeys { k -> keys.none { o -> o != k && k.startsWith("$o/") } }.values.map { labelOf(it) to it }
    }

    // ───────────────────────────── helpers ─────────────────────────────

    private fun installedEntries(app: Context): List<DownloadEntry> = runCatching {
        DownloadRegistry.init(app)
        DownloadRegistry.installedNow().filter { !it.installPath.isNullOrBlank() }
    }.getOrDefault(emptyList())

    private fun storeName(e: DownloadEntry): String = e.store.toString().lowercase(Locale.ROOT).replaceFirstChar { it.titlecase(Locale.ROOT) }

    private fun same(a: String?, b: String?): Boolean = a != null && b != null && canon(a) == canon(b)

    private fun canon(p: String): String = runCatching { File(p).canonicalPath }.getOrDefault(p).trimEnd('/')

    /** A game name for matching across parts: letters and digits only, lower case. */
    fun norm(s: String): String = s.lowercase(Locale.ROOT).filter { it.isLetterOrDigit() }.replace("tm", "")

    /** "Horizon_Zero_Dawn_u2122_Complete_Edition-279ec6a7" → "Horizon Zero Dawn™ Complete Edition". */
    private fun shaderGameName(folder: String): String {
        val base = folder.substringBeforeLast('-')
        val decoded = Regex("_u([0-9a-fA-F]{4})").replace(base) { m -> m.groupValues[1].toInt(16).toChar().toString() }
        return decoded.replace("__", ": ").replace('_', ' ').trim()
    }

    private fun lastUsed(path: String?): String {
        val t = path?.let { File(it).lastModified() } ?: 0L
        if (t <= 0) return ""
        return L("Last used %1\$s", java.text.DateFormat.getDateInstance(java.text.DateFormat.MEDIUM).format(java.util.Date(t)))
    }

    private fun containerName(app: Context, user: String): String {
        val f = File(app.filesDir, "imagefs/home/$user/.container")
        return runCatching { JSONObject(f.readText()).optString("name") }.getOrNull()?.takeIf { it.isNotBlank() } ?: user
    }

    private fun xboxNameFromManifest(dir: String?): String? = runCatching {
        val m = File(dir ?: return null, "appxmanifest.xml").takeIf { it.isFile } ?: File(dir, "AppxManifest.xml").takeIf { it.isFile } ?: return null
        Regex("<DisplayName>([^<]+)</DisplayName>").find(m.readText())?.groupValues?.get(1)?.trim()
    }.getOrNull()

    private fun apkBytes(app: Context): Long = runCatching {
        val ai = app.applicationInfo
        val paths = listOfNotNull(ai.sourceDir) + (ai.splitSourceDirs?.toList() ?: emptyList()) + listOfNotNull(ai.nativeLibraryDir)
        val m = Meter { false }
        paths.sumOf { m.size(it) }
    }.getOrDefault(0L)

    /** Android's own figure for the app: app + data (data includes the cache). Null when Android does not tell. */
    private fun androidBytes(app: Context): Long? = runCatching {
        val ssm = app.getSystemService(StorageStatsManager::class.java)
        val st = ssm.queryStatsForPackage(StorageManager.UUID_DEFAULT, app.packageName, Process.myUserHandle())
        st.appBytes + st.dataBytes
    }.getOrNull()?.takeIf { it > 0 }

    private fun volumes(app: Context, androidTotal: Long, folders: List<Item>): List<Volume> {
        val vols = runCatching { StorageRoots.list(app) }.getOrDefault(emptyList())
        val out = ArrayList<Volume>()
        val seen = HashSet<String>()
        for (v in vols) {
            val st = runCatching { StatFs(v.dir.path) }.getOrNull() ?: continue
            if (st.totalBytes <= 0) continue
            val id = "${st.totalBytes}:${v.removable}"
            if (!seen.add(id)) continue
            val c = canon(v.dir.absolutePath)
            val inFolders = folders.filter { it.dir != null && canon(it.dir).startsWith(c) }.sumOf { it.bytes }
            val ours = inFolders + if (v.removable) 0L else androidTotal
            out += Volume(if (v.removable) v.label else L("Phone"), v.removable, st.totalBytes, st.availableBytes, ours)
        }
        return out
    }

    /** A tiny reader for Steam's appmanifest_<id>.acf (only the fields used here). */
    private class Acf(val appId: Int, val name: String, val installDir: String, val stateFlags: Int) {
        companion object {
            fun read(f: File): Acf? = runCatching {
                val t = f.readText()
                fun v(k: String) = Regex("\"$k\"\\s+\"([^\"]*)\"", RegexOption.IGNORE_CASE).find(t)?.groupValues?.get(1)
                Acf(v("appid")?.toInt() ?: return null, v("name") ?: "", v("installdir") ?: "", v("StateFlags")?.toIntOrNull() ?: 0)
            }.getOrNull()
        }
    }

    /**
     * What containers and game shortcuts name: their settings files as text. A version is in use when its folder name
     * appears there as a whole word (so "3.2-0" does not match "13.2-0x").
     */
    private class References(private val text: String, val shaderKeys: Set<String>) {
        fun contains(token: String): Boolean {
            if (token.isBlank()) return true
            var i = text.indexOf(token)
            while (i >= 0) {
                val before = if (i == 0) ' ' else text[i - 1]
                val end = i + token.length
                val after = if (end >= text.length) ' ' else text[end]
                if (before in LEFT && after in RIGHT) return true
                i = text.indexOf(token, i + 1)
            }
            return false
        }

        /** A FEX code cache folder ("FEX-2612_55-…-0") is in use when that FEX is picked somewhere ("FEX-2612+55-…-0"). */
        fun fexInUse(folder: String): Boolean = contains(folder) || contains(folder.replace('_', '+'))

        companion object {
            private const val LEFT = " \t\n=-;,:/\"'"
            private const val RIGHT = " \t\n;,/\"'"

            fun read(app: Context): References {
                val sb = StringBuilder()
                File(app.filesDir, "imagefs/home").listFiles().orEmpty().forEach { home ->
                    runCatching { sb.append(File(home, ".container").readText()).append('\n') }
                }
                val keys = HashSet<String>()
                runCatching {
                    for (s in com.winlator.star.container.ContainerManager(app).loadShortcuts()) {
                        runCatching { sb.append(s.file.readText()).append('\n') }
                        runCatching { keys += com.winlator.star.XServerDisplayActivity.gameCacheKey(s) }
                    }
                }
                // The defaults new containers and games take.
                runCatching {
                    val prefs = androidx.preference.PreferenceManager.getDefaultSharedPreferences(app)
                    for ((k, v) in prefs.all) if (v is String) sb.append(k).append('=').append(v).append('\n')
                }
                return References(sb.toString(), keys)
            }
        }
    }

    /** Whether a Wine session is running (its files must not be cleared under it). */
    object WineRunning {
        fun now(): Boolean = runCatching {
            val me = Process.myUid()
            File("/proc").listFiles { f -> f.name.all(Char::isDigit) }.orEmpty().any { p ->
                runCatching {
                    if (Os.stat(p.path).st_uid != me) return@any false
                    val cmd = File(p, "cmdline").readText()
                    cmd.contains("wineserver") || cmd.contains("wine64") || cmd.contains("/wine ")
                }.getOrDefault(false)
            }
        }.getOrDefault(false)
    }

    // ───────────────────────────── acting ─────────────────────────────

    /**
     * Runs [op] (not the store uninstall or a move: the page runs those through the store's own code). Returns null on
     * success or a short reason.
     */
    fun run(ctx: Context, op: Op): String? {
        val app = ctx.applicationContext
        return runCatching {
            when (op) {
                is Op.Clear -> {
                    if (WineRunning.now()) return L("Close the game first.")
                    var ok = true
                    op.dirs.forEach { if (!FileUtils.clear(File(it))) ok = false }
                    if (ok) null else L("Some files could not be removed.")
                }
                is Op.Delete -> {
                    var ok = true
                    op.paths.forEach { p -> val f = File(p); if (f.exists() && !FileUtils.delete(f)) ok = false }
                    if (ok) null else L("Some files could not be removed.")
                }
                is Op.RemoveContent -> {
                    if (WineRunning.now()) return L("Close the game first.")
                    val cm = ContentsManager(app)
                    cm.syncContents()
                    val p = cm.getProfileByEntryName(op.entryName) ?: return L("It is already gone.")
                    cm.removeContent(p)
                    null
                }
                is Op.RemoveDriver -> {
                    if (WineRunning.now()) return L("Close the game first.")
                    AdrenotoolsManager(app).removeDriver(op.id)
                    null
                }
                is Op.UninstallXbox -> {
                    com.winlator.star.store.xbox.XboxDownloads.uninstall(app, op.id)
                    null
                }
                is Op.DeleteGameFolder -> deleteGameFolder(app, File(op.dir))
                is Op.UninstallStore, is Op.MoveSteam -> L("Not here.")
            }
        }.getOrElse { it.message ?: L("Failed") }
    }

    /** Shortcuts that start an exe inside [dir]. */
    fun shortcutsIn(app: Context, dir: File): List<com.winlator.star.container.Shortcut> = runCatching {
        val c = canon(dir.absolutePath)
        com.winlator.star.container.ContainerManager(app).loadShortcuts().filter { s ->
            val exe = if (s.path.startsWith("/")) s.path
            else runCatching { CopyGameToDriveC.parse(s).exeAndroid?.absolutePath }.getOrNull()
            exe != null && canon(exe).startsWith("$c/")
        }
    }.getOrDefault(emptyList())

    private fun deleteGameFolder(app: Context, dir: File): String? {
        if (WineRunning.now()) return L("Close the game first.")
        val shortcuts = shortcutsIn(app, dir)
        if (!FileUtils.delete(dir)) return L("Some files could not be removed.")
        var removed = 0
        for (s in shortcuts) {
            val lnk = File(s.file.path.substringBeforeLast('.') + ".lnk")
            if (s.file.delete()) {
                if (lnk.exists()) lnk.delete()
                runCatching { com.winlator.star.ui.screens.ShortcutsViewModel.disableOnScreen(app, s) }
                removed++
            }
        }
        if (removed > 0) runCatching { com.winlator.star.ui.screens.ShortcutsViewModel.notifyContainersChanged() }
        return null
    }

    // ───────────────────────────── last result ─────────────────────────────

    private fun file(app: Context) = File(app.filesDir, "storage_scan.json")

    private fun save(app: Context, r: Result) = runCatching {
        fun items(list: List<Item>) = JSONArray().apply {
            list.forEach { i ->
                put(JSONObject().put("k", i.key).put("t", i.title).put("s", i.sub).put("b", i.bytes).put("g", i.group)
                    .put("kind", i.kind?.name).put("d", i.dir).put("use", i.inUse).put("no", i.notUsed).put("re", i.rebuilds)
                    .put("lo", i.leftover).put("keep", i.keep).put("sg", i.suggest).put("so", i.suggestOn)
                    .put("gm", i.game).put("gt", i.gameTitle).put("ops", JSONArray().apply { i.ops.forEach { put(opJson(it)) } }))
            }
        }
        val vols = JSONArray().apply { r.volumes.forEach { v -> put(JSONObject().put("l", v.label).put("r", v.removable).put("t", v.total).put("f", v.free).put("o", v.ours)) } }
        file(app).writeText(JSONObject().put("v", 1).put("time", r.time).put("total", r.androidTotal).put("in", items(r.inside)).put("out", items(r.folders)).put("vol", vols).toString())
    }

    /** The last result, or null (first visit, or a file from another version). */
    fun load(ctx: Context): Result? = runCatching {
        val j = JSONObject(file(ctx.applicationContext).readText())
        if (j.optInt("v") != 1) return null
        fun items(a: JSONArray) = (0 until a.length()).map { n ->
            val o = a.getJSONObject(n)
            val ops = o.optJSONArray("ops")?.let { oa -> (0 until oa.length()).mapNotNull { opFrom(oa.getJSONObject(it)) } } ?: emptyList()
            Item(o.getString("k"), o.getString("t"), o.optString("s"), o.getLong("b"), o.getString("g"),
                o.optString("kind").takeIf { it.isNotEmpty() && it != "null" }?.let { runCatching { Kind.valueOf(it) }.getOrNull() },
                o.optString("d").takeIf { it.isNotEmpty() && it != "null" }, o.optBoolean("use"), o.optBoolean("no"), o.optBoolean("re"),
                o.optBoolean("lo"), o.optBoolean("keep"), ops, o.optBoolean("sg"), o.optBoolean("so"),
                o.optString("gm").takeIf { it.isNotEmpty() && it != "null" }, o.optString("gt").takeIf { it.isNotEmpty() && it != "null" })
        }
        val va = j.getJSONArray("vol")
        val vols = (0 until va.length()).map { n -> va.getJSONObject(n).let { Volume(it.getString("l"), it.getBoolean("r"), it.getLong("t"), it.getLong("f"), it.getLong("o")) } }
        Result(j.getLong("time"), j.getLong("total"), items(j.getJSONArray("in")), items(j.getJSONArray("out")), vols)
    }.getOrNull()

    private fun opJson(op: Op): JSONObject = when (op) {
        is Op.Clear -> JSONObject().put("o", "clear").put("p", JSONArray(op.dirs))
        is Op.Delete -> JSONObject().put("o", "del").put("p", JSONArray(op.paths))
        is Op.RemoveContent -> JSONObject().put("o", "cnt").put("v", op.entryName)
        is Op.RemoveDriver -> JSONObject().put("o", "drv").put("v", op.id)
        is Op.UninstallXbox -> JSONObject().put("o", "xbox").put("v", op.id)
        is Op.UninstallStore -> JSONObject().put("o", "store").put("v", op.key)
        is Op.DeleteGameFolder -> JSONObject().put("o", "folder").put("v", op.dir)
        is Op.MoveSteam -> JSONObject().put("o", "move").put("v", op.appId.toString())
    }

    private fun opFrom(o: JSONObject): Op? {
        fun list() = o.optJSONArray("p")?.let { a -> (0 until a.length()).map { a.getString(it) } } ?: emptyList()
        val v = o.optString("v")
        return when (o.optString("o")) {
            "clear" -> Op.Clear(list())
            "del" -> Op.Delete(list())
            "cnt" -> Op.RemoveContent(v)
            "drv" -> Op.RemoveDriver(v)
            "xbox" -> Op.UninstallXbox(v)
            "store" -> Op.UninstallStore(v)
            "folder" -> Op.DeleteGameFolder(v)
            "move" -> v.toIntOrNull()?.let { Op.MoveSteam(it) }
            else -> null
        }
    }

    private fun L(english: String, vararg args: Any?): String = com.winlator.star.ui.simple.L(english, *args)
}
