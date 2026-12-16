package com.K1rAQu.Machlator

import `in`.dragonbra.javasteam.enums.EResult
import `in`.dragonbra.javasteam.steam.authentication.AuthSessionDetails
import `in`.dragonbra.javasteam.steam.authentication.AuthenticationException
import `in`.dragonbra.javasteam.steam.authentication.IAuthenticator
import `in`.dragonbra.javasteam.steam.authentication.IChallengeUrlChanged
import `in`.dragonbra.javasteam.steam.authentication.SteamAuthentication
import `in`.dragonbra.javasteam.steam.cdn.Client
import `in`.dragonbra.javasteam.steam.cdn.Server
import `in`.dragonbra.javasteam.steam.handlers.steamapps.License
import `in`.dragonbra.javasteam.steam.handlers.steamcontent.SteamContent
import `in`.dragonbra.javasteam.types.ChunkData
import `in`.dragonbra.javasteam.types.DepotManifest
import kotlinx.coroutines.GlobalScope
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import `in`.dragonbra.javasteam.steam.handlers.steamapps.PICSRequest
import `in`.dragonbra.javasteam.steam.handlers.steamapps.SteamApps
import `in`.dragonbra.javasteam.steam.handlers.steamapps.callback.LicenseListCallback
import `in`.dragonbra.javasteam.steam.handlers.steamuser.LogOnDetails
import `in`.dragonbra.javasteam.steam.handlers.steamuser.SteamUser
import `in`.dragonbra.javasteam.steam.handlers.steamuser.callback.LoggedOffCallback
import `in`.dragonbra.javasteam.steam.handlers.steamuser.callback.LoggedOnCallback
import `in`.dragonbra.javasteam.steam.steamclient.SteamClient
import `in`.dragonbra.javasteam.steam.steamclient.callbackmgr.CallbackManager
import `in`.dragonbra.javasteam.steam.steamclient.callbacks.ConnectedCallback
import `in`.dragonbra.javasteam.steam.steamclient.callbacks.DisconnectedCallback
import `in`.dragonbra.javasteam.types.KeyValue
import java.util.concurrent.CompletableFuture
import java.util.concurrent.TimeUnit

/**
 * EXPERIMENTAL (branch experimental/steam): a session with the Steam network through the JavaSteam library, as far as
 * the launcher needs it: signing in with a QR code, and the list of the account's games that have a macOS build.
 *
 * No Android classes here, so the same code runs in the PC test (tests/test_steam). Every call blocks; the launcher
 * calls them from a worker thread. Signing in is done by
 * scanning a code with the Steam mobile app or with a name and password the player types (passed to the library, never stored), and what is kept afterwards is the refresh token Steam issues.
 */
class SteamSession(private val log: (String) -> Unit = {}) {

    /** A depot of an app: a set of files for some platform. */
    class Depot(val id: Int, val os: String, val arch: String, val bytes: Long, val language: String,
                /** The id of the depot's current file list (branch "public"); 0 when Steam names none. */
                val manifestId: Long = 0, /** Set when the depot belongs to an add-on (DLC) with an app id of its own. */ val dlcAppId: Int = 0,
                /** Set when the depot is another app's, shared with this one (redistributables). */ val fromAppId: Int = 0)

    class Game(val appId: Int, val name: String, val type: String, val osList: String, val depots: List<Depot>,
               /** Steam's "osextended": what the publisher declared beyond the platform, e.g. "macos64,macosapplesilicon". */
               val osExtended: String = "",
               /** The store's small picture of the game (231x87), as a path under [PICTURES]; "" when there is none. */
               val picture: String = "",
               /** For an add-on (type "DLC"): the app id of the game it belongs to. */
               val parent: Int = 0,
               /** What Steam's own launcher offers to start on a Mac (appinfo config/launch with oslist macos). */
               val macLaunch: List<Launch> = emptyList()) {
        val isGame: Boolean get() = type.equals("game", ignoreCase = true)
        val isAddOn: Boolean get() = type.equals("dlc", ignoreCase = true)
        val pictureUrl: String? get() = if (picture.isEmpty()) null else "$PICTURES/$appId/$picture"
        /**
         * The processor of the macOS build as the publisher declared it to Steam: [MAC_ARM] when the build is marked
         * for Apple silicon, [MAC_INTEL] when it is marked 64-bit only, [MAC_UNKNOWN] when nothing is declared (older
         * games, as a rule made for Intel). A declaration, not a look at the executable.
         */
        val macProcessor: Int get() {
            val flags = osExtended.split(',').map { it.trim() }
            return when {
                "macosapplesilicon" in flags -> MAC_ARM
                "macos64" in flags -> MAC_INTEL
                else -> MAC_UNKNOWN
            }
        }
        /** Depots that hold macOS files (a depot with no platform named holds files for every platform). */
        val macDepots: List<Depot> get() = depots.filter { "macos" in it.os.split(',') && !superseded(it) }
        /**
         * A Mac depot marked 32-bit of a game that has a 64-bit one beside it (10 of the 1497 best-selling Mac games,
         * 2026-12-15: Grim Fandango, Psychonauts, Armello ...): the same game once more, which Steam's own client gives
         * only to a 32-bit system. Up to 0.3.97 both were downloaded into one folder.
         */
        fun superseded(d: Depot): Boolean = d.arch == "32" && "macos" in d.os.split(',') &&
            depots.any { it.arch == "64" && "macos" in it.os.split(',') && it.manifestId != 0L && it.dlcAppId == 0 }
        /**
         * Whether there is a macOS build to download: a depot with a public file list that is for macOS, or - where
         * the game says it runs on macOS - for every platform. The game's word alone is not enough: of 171 games of
         * one account that said "macos", 4 had Windows depots only and others a macOS depot with no public file list.
         */
        val hasMac: Boolean get() {
            val listed = depots.filter { it.manifestId != 0L && it.dlcAppId == 0 }
            return listed.any { "macos" in it.os.split(',') } || ("macos" in osList.split(',') && listed.any { it.os.isEmpty() })
        }
        /** The game's page says it runs on the Mac; whether there are files for it says [hasMac]. */
        val saysMac: Boolean get() = "macos" in osList.split(',')
        /** What Steam says about the processor of the macOS build: "arm64", "x86_64", or "" when it says nothing. */
        val macArch: String get() = macDepots.map { it.arch }.filter { it.isNotEmpty() }.distinct().joinToString(",")
        /**
         * What a download of the macOS build takes: the macOS depots and those for every platform, without add-ons,
         * other apps' depots and language packs. A depot marked "english" is not a pack but the game itself (seen on
         * Brawlhalla, whose only macOS depot is marked so: leaving it out showed the game as 0.0 GB). 0 = not known.
         */
        val macBytes: Long get() = (macDepots + depots.filter { it.os.isEmpty() })
            .filter { (it.language.isEmpty() || it.language == "english") && it.dlcAppId == 0 && (it.fromAppId == 0 || it.fromAppId == appId) }.sumOf { it.bytes }
    }

    /**
     * One entry of Steam's launch options: [app] is the .app bundle it starts, as a path inside the install folder
     * ("tld.app", "Game/Game.app"); [description] what Steam's launcher shows for it ("" for the default entry).
     */
    class Launch(val app: String, val description: String, val type: String)

    class SignedIn(val account: String, val refreshToken: String)

    private val client = SteamClient()
    private val manager = CallbackManager(client)
    private val user = client.getHandler(SteamUser::class.java)!!
    private val apps = client.getHandler(SteamApps::class.java)!!
    @Volatile private var running = false
    /** True from a successful logon until the connection is lost or closed. */
    @Volatile var alive = false
        private set
    /** The download region (cell id) Steam gave at the last logon; 0 before one. */
    @Volatile var logonCell = 0
        private set
    @Volatile private var connected = CompletableFuture<Boolean>()
    @Volatile private var loggedOn = CompletableFuture<EResult>()
    @Volatile private var licenses = CompletableFuture<List<License>>()
    private var pump: Thread? = null

    init {
        manager.subscribe(ConnectedCallback::class.java) { connected.complete(true) }
        manager.subscribe(DisconnectedCallback::class.java) {
            log("steam: disconnected")
            alive = false
            connected.complete(false)
            loggedOn.complete(EResult.NoConnection)
        }
        manager.subscribe(LoggedOnCallback::class.java) {
            alive = it.result == EResult.OK
            if (it.result == EResult.OK) { logonCell = it.cellID; log("steam: logged on, Steam's download region (cell) for this connection: ${it.cellID}") }
            loggedOn.complete(it.result)
        }
        manager.subscribe(LicenseListCallback::class.java) { licenses.complete(it.licenseList) }
        // Why Steam ended the session (LogonSessionReplaced: another logon of the account took its place); the
        // disconnect that follows says nothing.
        manager.subscribe(LoggedOffCallback::class.java) { log("steam: logged off by Steam: ${it.result}") }
    }

    /** Connects to a Steam server. False when none answered in time. */
    fun connect(timeoutSec: Long = 30): Boolean {
        connected = CompletableFuture()
        if (!running) {
            running = true
            pump = Thread({ while (running) manager.runWaitCallbacks(500L) }, "mlr-steam").apply { isDaemon = true; start() }
        }
        client.connect()
        return try { connected.get(timeoutSec, TimeUnit.SECONDS) } catch (e: Exception) { log("steam: connect: $e"); false }
    }

    fun close() {
        try { client.disconnect() } catch (_: Exception) {}
        running = false
    }

    /**
     * Starts signing in with a QR code. [onUrl] gets the address to show as a QR code, again each time Steam replaces
     * it (about every half minute); the call returns when the code was approved in the Steam mobile app, or null when
     * that did not happen (refused, timed out, connection lost).
     */
    fun signInWithQr(deviceName: String, onUrl: (String) -> Unit): SignedIn? {
        return try {
            val details = AuthSessionDetails().apply { deviceFriendlyName = deviceName; persistentSession = true }
            val session = SteamAuthentication(client).beginAuthSessionViaQR(details).get(30, TimeUnit.SECONDS)
            session.challengeUrlChanged = IChallengeUrlChanged { s -> s?.challengeUrl?.let(onUrl) }
            onUrl(session.challengeUrl)
            val r = session.pollingWaitForResult().get()
            SignedIn(r.accountName, r.refreshToken)
        } catch (e: Exception) {
            log("steam: QR sign-in: $e")
            null
        }
    }

    /** Why the last sign-in attempt failed, as Steam or the library put it; "" when it did not fail. */
    @Volatile var lastError: String = ""
        private set

    /**
     * Signs in with the account's name and password, typed by the player; neither is kept by this class. Steam then
     * wants a second step, whichever the account has: [onWaitingForApp] is called when the sign-in is to be approved
     * in the Steam mobile app; [askCode] when a code must be typed - its first argument is "" for the code the Steam
     * app shows, or the masked address a code was mailed to; the second says the previous code was wrong. [askCode]
     * runs on a worker thread and may wait for the player; null from it gives the sign-in up.
     */
    fun signInWithPassword(deviceName: String, account: String, password: String,
                           askCode: (String, Boolean) -> String?, onWaitingForApp: () -> Unit): SignedIn? {
        lastError = ""
        fun code(mailedTo: String, wrong: Boolean) = CompletableFuture.supplyAsync<String> {
            askCode(mailedTo, wrong) ?: throw java.util.concurrent.CancellationException("no code given")
        }
        return try {
            val details = AuthSessionDetails().apply {
                username = account
                this.password = password
                deviceFriendlyName = deviceName
                persistentSession = true
                authenticator = object : IAuthenticator {
                    override fun getDeviceCode(previousCodeWasIncorrect: Boolean) = code("", previousCodeWasIncorrect)
                    override fun getEmailCode(email: String?, previousCodeWasIncorrect: Boolean) = code(email ?: "?", previousCodeWasIncorrect)
                    override fun acceptDeviceConfirmation(): CompletableFuture<Boolean> {
                        onWaitingForApp()
                        return CompletableFuture.completedFuture(true)
                    }
                }
            }
            val session = SteamAuthentication(client).beginAuthSessionViaCredentials(details).get(30, TimeUnit.SECONDS)
            val r = session.pollingWaitForResult().get()
            SignedIn(r.accountName, r.refreshToken)
        } catch (e: Exception) {
            var cause: Throwable = e
            while (cause.cause != null && cause !is AuthenticationException) cause = cause.cause!!
            lastError = if (cause is AuthenticationException) "${cause.result ?: ""} ${cause.message ?: ""}".trim() else cause.toString()
            log("steam: password sign-in: $lastError")
            null
        }
    }

    /**
     * What tells this session apart from other sessions of the account that come from the same address (Steam's
     * "login id"). Steam keeps one session per account, public address and login id: a new logon with the same id ends
     * the older session (LogonSessionReplaced). Left to the library, the id is made of the device's local address, the
     * way Valve's own client makes its id, so this session and the Steam host's (Valve's client in the ":steam"
     * process, [SteamHost]) ended each other: reading the Steam tab or starting a download took the host's sign-in
     * away, and a game started with Steam afterwards waited a minute for a host that was no longer signed in
     * (2026-12-13, The Long Dark: "Try again" on the start screen got through; the host's fresh logon then ended this
     * session). A number of its own for each session object.
     */
    private val loginId: Int = java.security.SecureRandom().nextInt()

    /** Logs on with a refresh token from [signInWithQr]. Returns Steam's result name, "OK" on success. */
    fun logOn(account: String, refreshToken: String, timeoutSec: Long = 30): String {
        loggedOn = CompletableFuture()
        licenses = CompletableFuture()
        user.logOn(LogOnDetails().apply { username = account; accessToken = refreshToken; shouldRememberPassword = true; loginID = loginId })
        return try { loggedOn.get(timeoutSec, TimeUnit.SECONDS).name } catch (e: Exception) { "Timeout" }
    }

    /** Logs on without an account: enough to read the public description of an app (used by the PC test). */
    fun logOnAnonymous(timeoutSec: Long = 30): String {
        loggedOn = CompletableFuture()
        user.logOnAnonymous()
        return try { loggedOn.get(timeoutSec, TimeUnit.SECONDS).name } catch (e: Exception) { "Timeout" }
    }

    /** The apps the signed-in account owns (every type: games, tools, DLC), described. Slow for a large account. */
    fun ownedApps(timeoutSec: Long = 120): List<Game> {
        val owned = licenses.get(timeoutSec, TimeUnit.SECONDS)
        log("steam: ${owned.size} licences")
        val appIds = LinkedHashSet<Int>()
        for (part in owned.map { PICSRequest(it.packageID, it.accessToken) }.chunked(200)) {
            val set = apps.picsGetProductInfo(emptyList(), part).toFuture().get(timeoutSec, TimeUnit.SECONDS)
            for (cb in set.results) for (pkg in cb.packages.values)
                for (kv in child(pkg.keyValues, "appids")?.children.orEmpty()) kv.value?.toIntOrNull()?.let { appIds += it }
        }
        log("steam: ${appIds.size} apps in those licences")
        return describe(appIds.toList(), timeoutSec)
    }

    /** Descriptions of the given apps; one the account (or an anonymous session) may not read is left out. */
    fun describe(appIds: List<Int>, timeoutSec: Long = 120): List<Game> {
        val out = ArrayList<Game>()
        for (part in appIds.chunked(200)) {
            val tokens = apps.picsGetAccessTokens(part, emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS).appTokens
            val set = apps.picsGetProductInfo(part.map { PICSRequest(it, tokens[it] ?: 0L) }, emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS)
            for (cb in set.results) for (app in cb.apps.values) game(app.id, app.keyValues)?.let { out += it }
        }
        return out
    }

    // ---------------------------------------------------------------- content (what a download is made of)

    private val content = client.getHandler(SteamContent::class.java)!!
    private val cdn by lazy { Client(client) }

    /**
     * Steam's content servers this session may download from, the least loaded first. [cellId]: the download region
     * to ask for (null: the one Steam gave at logon). Each server's own region is in [Server.cellId].
     */
    @OptIn(kotlinx.coroutines.DelicateCoroutinesApi::class)
    fun contentServers(timeoutSec: Long = 30, cellId: Int? = null): List<Server> {
        val all = runBlocking { withTimeout(timeoutSec * 1000) { content.getServersForSteamPipe(cellId, null, GlobalScope).await() } }
        val usable = all.filter { (it.type == "SteamCache" || it.type == "CDN") && !it.steamChinaOnly && it.allowedAppIds.isEmpty() }
        log("steam: ${all.size} content servers for cell ${cellId ?: "of the logon ($logonCell)"}, ${usable.size} usable: " +
            usable.sortedBy { it.weightedLoad }.joinToString(" ") { "${it.host}[cell ${it.cellId}, load ${it.load}]" })
        return usable.sortedBy { it.weightedLoad }
    }

    /** A token some content servers want beside the request; null when Steam gives none (most servers need none). */
    @OptIn(kotlinx.coroutines.DelicateCoroutinesApi::class)
    fun cdnAuthToken(appId: Int, depotId: Int, host: String, timeoutSec: Long = 30): String? {
        val r = runBlocking { withTimeout(timeoutSec * 1000) { content.getCDNAuthToken(appId, depotId, host, GlobalScope).await() } }
        if (r.result != EResult.OK) { log("steam: no CDN token for depot $depotId at $host: ${r.result}"); return null }
        return r.token
    }

    /**
     * The key a depot's files are encrypted with; null when Steam refuses it (the account has no right to the depot).
     * An answer that only says "not now" is asked for again and then thrown: up to 0.3.97 it counted as a refusal, so
     * the depot was left out of the download as not owned, and the game out of the list for good.
     */
    fun depotKey(appId: Int, depotId: Int, timeoutSec: Long = 30): ByteArray? {
        var last = EResult.Invalid
        for (attempt in 0 until KEY_ATTEMPTS) {
            if (attempt > 0) Thread.sleep(1000L * attempt)
            val r = apps.getDepotDecryptionKey(depotId, appId).toFuture().get(timeoutSec, TimeUnit.SECONDS)
            if (r.result == EResult.OK) return r.depotKey
            last = r.result
            log("steam: no key for depot $depotId of app $appId: ${r.result}")
            if (r.result !in NOT_NOW) return null
        }
        throw IllegalStateException("Steam did not answer about depot $depotId: $last")
    }

    /** A depot's list of files (names decrypted with [key]). Throws when Steam or the server refuses. */
    @OptIn(kotlinx.coroutines.DelicateCoroutinesApi::class)
    fun manifest(appId: Int, depotId: Int, manifestId: Long, key: ByteArray, server: Server, timeoutSec: Long = 120): DepotManifest {
        val code = runBlocking {
            withTimeout(timeoutSec * 1000) { content.getManifestRequestCode(depotId, appId, manifestId, "public", null, GlobalScope).await() }
        }
        if (code == 0L) throw IllegalStateException("Steam gave no request code for manifest $manifestId of depot $depotId (no access)")
        return cdn.downloadManifestFuture(depotId, manifestId, code, server, key).get(timeoutSec, TimeUnit.SECONDS)
    }

    /** Downloads one chunk, decrypted and unpacked, into [dest]; returns its length. The library checks its checksum. */
    fun chunk(depotId: Int, chunk: ChunkData, key: ByteArray, server: Server, dest: ByteArray, timeoutSec: Long = 120, token: String? = null): Int =
        (if (token == null) cdn.downloadDepotChunkFuture(depotId, chunk, server, dest, key)
        else cdn.downloadDepotChunkFuture(depotId, chunk, server, dest, key, null, token)).get(timeoutSec, TimeUnit.SECONDS)

    /** Steam's whole description of an app as text, for looking at what it holds (the PC probe prints it). */
    fun appInfoText(appId: Int, timeoutSec: Long = 60): String {
        val tokens = apps.picsGetAccessTokens(listOf(appId), emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS).appTokens
        val set = apps.picsGetProductInfo(listOf(PICSRequest(appId, tokens[appId] ?: 0L)), emptyList()).toFuture().get(timeoutSec, TimeUnit.SECONDS)
        val out = java.io.ByteArrayOutputStream()
        for (cb in set.results) cb.apps[appId]?.keyValues?.saveToStream(out, false)
        return out.toString("UTF-8")
    }

    companion object {
        private const val KEY_ATTEMPTS = 3
        /** Results that say nothing about the account's rights. */
        private val NOT_NOW = setOf(EResult.Busy, EResult.Timeout, EResult.ServiceUnavailable, EResult.NoConnection, EResult.RateLimitExceeded,
            EResult.TryAnotherCM, EResult.NotLoggedOn, EResult.ConnectFailed, EResult.RemoteCallFailed, EResult.ServiceReadOnly)
        const val MAC_UNKNOWN = 0
        const val MAC_INTEL = 1
        const val MAC_ARM = 2
        /** Where Steam serves the pictures of its store pages from. */
        const val PICTURES = "https://shared.steamstatic.com/store_item_assets/steam/apps"

        // KeyValue.get() never returns null (it returns an "invalid" node), so absence is tested by name here.
        private fun child(kv: KeyValue?, name: String): KeyValue? = kv?.children?.firstOrNull { it.name.equals(name, ignoreCase = true) }
        private fun text(kv: KeyValue?, vararg path: String): String {
            var at = kv
            for (p in path) at = child(at, p)
            return at?.value ?: ""
        }

        /**
         * Reads Steam's description of an app ("appinfo"). Null when it has no name (not readable by this session).
         * Every game gets the public branch, its newest build (user, 2026-12-11: the launcher is general; 0.3.26 held
         * Cyberpunk 2077 at the branch "2_5_old").
         */
        fun game(appId: Int, kv: KeyValue): Game? {
            val name = text(kv, "common", "name")
            if (name.isEmpty()) return null
            val depots = ArrayList<Depot>()
            for (d in child(kv, "depots")?.children.orEmpty()) {
                val id = d.name?.toIntOrNull() ?: continue  // other entries of this list are settings, not depots
                if (child(d, "depotfromapp") != null && child(d, "manifests") == null) continue  // shared redistributables
                depots += Depot(id, text(d, "config", "oslist"), text(d, "config", "osarch"),
                    text(d, "manifests", "public", "size").toLongOrNull() ?: 0L, text(d, "config", "language"),
                    text(d, "manifests", "public", "gid").toLongOrNull() ?: 0L, text(d, "dlcappid").toIntOrNull() ?: 0,
                    text(d, "depotfromapp").toIntOrNull() ?: 0)
            }
            return Game(appId, name, text(kv, "common", "type"), text(kv, "common", "oslist"), depots, text(kv, "common", "osextended"),
                text(kv, "common", "small_capsule", "english").takeIf { p -> p.isNotEmpty() && !p.contains("..") && p.all { it.isLetterOrDigit() || it in "/._-" } } ?: "",
                text(kv, "common", "parent").toIntOrNull() ?: 0, macLaunch(kv))
        }

        /**
         * The macOS entries of appinfo config/launch: { "0" { "executable" "tld.app" "description" "..." "type"
         * "default" "config" { "oslist" "macos" "betakey" "..." } } ... }. Entries of a beta branch are left out (the
         * download is the public branch), and so are those whose executable is not inside a .app bundle.
         */
        fun macLaunch(kv: KeyValue): List<Launch> {
            val out = ArrayList<Launch>()
            for (e in child(child(kv, "config"), "launch")?.children.orEmpty()) {
                val os = text(e, "config", "oslist").split(',').map { it.trim().lowercase() }.filter { it.isNotEmpty() }
                if (os.isNotEmpty() && "macos" !in os) continue  // no oslist: kept only when it names a .app (below)
                if (text(e, "config", "betakey").isNotEmpty()) continue
                val app = appOf(text(e, "executable")) ?: continue
                val desc = text(e, "description_loc", "english").ifEmpty { text(e, "description") }
                out += Launch(app, desc.trim(), text(e, "type"))
            }
            return out.distinctBy { it.app.lowercase() }
        }

        /** "tld_dlc\\wintermute\\tld.app/Contents/MacOS/tld" -> "tld_dlc/wintermute/tld.app"; null without a .app part. */
        fun appOf(executable: String): String? {
            val parts = executable.replace('\\', '/').split('/').filter { it.isNotEmpty() && it != "." }
            val i = parts.indexOfFirst { it.endsWith(".app", ignoreCase = true) }
            if (i < 0 || parts.take(i + 1).any { it == ".." }) return null
            return parts.take(i + 1).joinToString("/")
        }
    }
}
