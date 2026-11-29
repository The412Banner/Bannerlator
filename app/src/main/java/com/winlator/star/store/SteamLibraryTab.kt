package com.winlator.star.store

import com.winlator.star.ui.screens.outlinedMenuCard
import android.app.Activity
import android.content.Intent
import androidx.annotation.StringRes
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.GridItemSpan
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.Sort
import com.winlator.star.ui.theme.LabButton as Button
import androidx.compose.material3.ButtonDefaults
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import com.winlator.star.ui.theme.LabOutlinedButton as OutlinedButton
import androidx.compose.material3.Text
import com.winlator.star.ui.theme.LabTextButton as TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.foundation.focusGroup
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalFocusManager
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.res.stringResource
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import kotlinx.coroutines.launch
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import com.winlator.star.R
import com.winlator.star.ui.deck.LocalXmbGroup
import com.winlator.star.ui.deck.XmbInk
import com.winlator.star.ui.deck.rememberScreenScale
import com.winlator.star.ui.deck.rememberXmbHighlightItem
import com.winlator.star.ui.deck.xmbCardFill
import com.winlator.star.ui.deck.xmbCardLine
import com.winlator.star.ui.deck.xmbGlassCard
import com.winlator.star.ui.deck.xmbInner
import com.winlator.star.store.compose.AddResultDialog
import com.winlator.star.store.compose.AddShortcutResult
import com.winlator.star.store.compose.AddToShortcutsRequest
import com.winlator.star.store.compose.ContainerPickerDialog
import com.winlator.star.store.compose.openShortcutsScreen
import com.winlator.star.ui.screens.OutlinedAlertDialog
import com.winlator.star.ui.deck.deckShape

/**
 * The **Library** tab: the owned-games grid, moved here out of [SteamGamesActivity] so the tab host
 * and the standalone activity render one implementation rather than two.
 *
 * [rememberSteamLibrary] owns the library state (rows, sync status, the repository event listener,
 * the stale-library auto-sync). The storefront host holds ONE of those and feeds both this tab and
 * the Store tab's "do I own this?" set, so a granted free license lights up in both places at once.
 *
 * Two view modes, both preserved from the original screen:
 *  - `grid` — the storefront's capsule card (art + name + Download/Play), 2 columns in portrait and
 *    as many as fit in landscape via [GridCells.Adaptive].
 *  - `list` — the detailed row (developer / genres / size / Metacritic / Launch + Remove/Uninstall).
 */

/**
 * The Library tab's type chips.
 *
 * [GAMES] is the DEFAULT and reproduces the behaviour the tab has always had, so an update never
 * silently drops demos into someone's library — seeing them is opt-in.
 *
 * [ALL] is deliberately Games ∪ Demos and NOT "every app type". The library rows also carry `dlc`,
 * `config`, `tool`, `music` and `video` entries, which are infrastructure the user never launches;
 * surfacing them would make the tab worse, not more complete.
 */
enum class LibraryTypeFilter(val label: String) {
    ALL("All"),
    GAMES("Games"),
    DEMOS("Demos"),
    /** Games ∪ Demos that are downloaded on this device — what the user can launch right now. */
    INSTALLED("Installed"),
    ;

    /**
     * Whether [game] belongs under this chip.
     *
     * The allowlist check is not incidental: a handful of appIds (Lossless Scaling and friends) are
     * not `type == "game"` but are deliberately surfaced anyway — see `SteamRepository`'s
     * LIBRARY_ALLOWLIST. They belong under Games, and therefore under All.
     */
    fun accepts(game: SteamGame): Boolean = when (this) {
        GAMES -> isGame(game)
        DEMOS -> game.type == TYPE_DEMO
        ALL -> isGame(game) || game.type == TYPE_DEMO
        INSTALLED -> (isGame(game) || game.type == TYPE_DEMO) && game.isInstalled
    }

    fun filter(games: List<SteamGame>): List<SteamGame> = games.filter { accepts(it) }

    /** Copy shown when this chip matches nothing. */
    fun emptyMessage(): String = when (this) {
        GAMES -> "No games in your library"
        DEMOS -> "No demos in your library"
        INSTALLED -> "Nothing installed yet"
        ALL -> "No games yet"
    }

    companion object {
        const val TYPE_GAME = "game"
        const val TYPE_DEMO = "demo"

        private fun isGame(game: SteamGame): Boolean =
            game.type == TYPE_GAME || SteamRepository.LIBRARY_ALLOWLIST.contains(game.appId)

        /** Parse a persisted name, falling back to the opt-in-safe default. */
        fun fromName(name: String?): LibraryTypeFilter =
            entries.firstOrNull { it.name == name } ?: GAMES
    }
}

/** A–Z by name: case-insensitive, with the appId as the final tie-break so the order is total. */
private val LIBRARY_BY_NAME = Comparator<SteamGame> { a, b ->
    val byName = a.name.lowercase().compareTo(b.name.lowercase())
    if (byName != 0) byName else a.appId.compareTo(b.appId)
}

/**
 * The Library tab's sort. [NAME] is the DEFAULT and is exactly the order the tab has always used.
 *
 * [RATING] is Steam USER reviews, grouped under Steam's own rating labels from best to worst (see
 * [ratingLevel]). Only games with at least [SteamReviewScores.MIN_RANKED_REVIEWS] reviews are ranked;
 * the rest, and every unrated game, form a last group ordered A–Z. Inside a rating group: percent
 * positive, then more reviews, then name.
 */
enum class LibrarySort(@StringRes val labelRes: Int) {
    NAME(R.string.steam_libsort_name),
    RATING(R.string.steam_libsort_rating),
    ;

    fun comparator(): Comparator<SteamGame> = when (this) {
        NAME -> LIBRARY_BY_NAME
        RATING -> Comparator<SteamGame> { a, b ->
            val la = ratingLevel(a)
            val lb = ratingLevel(b)
            when {
                la != lb -> la.compareTo(lb)
                la == RATING_UNRANKED -> LIBRARY_BY_NAME.compare(a, b)
                a.reviewPercent != b.reviewPercent -> b.reviewPercent.compareTo(a.reviewPercent)
                a.reviewTotal != b.reviewTotal -> b.reviewTotal.compareTo(a.reviewTotal)
                else -> LIBRARY_BY_NAME.compare(a, b)
            }
        }
    }

    companion object {
        /** Parse a persisted name, falling back to A–Z (what the tab did before there was a choice). */
        fun fromName(name: String?): LibrarySort =
            entries.firstOrNull { it.name == name } ?: NAME
    }
}

/** Steam's own review labels, best to worst — the rating sort's group order. Index = group level. */
private val RATING_LEVELS = listOf(
    "Overwhelmingly Positive",
    "Very Positive",
    "Positive",
    "Mostly Positive",
    "Mixed",
    "Mostly Negative",
    "Negative",
    "Very Negative",
    "Overwhelmingly Negative",
)

/** The last group: fewer than [SteamReviewScores.MIN_RANKED_REVIEWS] reviews, or no rating at all. */
private const val RATING_UNRANKED = 9 // == RATING_LEVELS.size

/**
 * Which rating-sort group [game] belongs to: an index into [RATING_LEVELS], or [RATING_UNRANKED].
 *
 * Only a game with at least [SteamReviewScores.MIN_RANKED_REVIEWS] reviews qualifies, however high
 * its percent. A qualifying game is grouped by Steam's stored label; when that is blank or not one
 * of the nine known labels, the group is derived from the percent (95+ Overwhelmingly Positive,
 * 80-94 Very Positive, 70-79 Mostly Positive, 40-69 Mixed, 20-39 Mostly Negative, below 20 Very Negative).
 */
internal fun ratingLevel(game: SteamGame): Int {
    if (game.reviewPercent < 0 || game.reviewTotal < SteamReviewScores.MIN_RANKED_REVIEWS) {
        return RATING_UNRANKED
    }
    val desc = game.reviewDesc.trim()
    val byLabel = RATING_LEVELS.indexOfFirst { it.equals(desc, ignoreCase = true) }
    if (byLabel >= 0) return byLabel
    val p = game.reviewPercent
    return when {
        p >= 95 -> 0
        p >= 80 -> 1
        p >= 70 -> 3
        p >= 40 -> 4
        p >= 20 -> 5
        else -> 7
    }
}

/** A header plus the games under it, in the rating sort. [level] as in [ratingLevel]. */
internal class LibrarySection(val level: Int, val games: List<SteamGame>)

/**
 * Split [sorted] (already in [LibrarySort.RATING] order, after any search filter) into its groups.
 * Groups with no games are simply absent, so no empty header is ever drawn.
 */
internal fun buildRatingSections(sorted: List<SteamGame>): List<LibrarySection> =
    sorted.groupBy { ratingLevel(it) }.map { (level, games) -> LibrarySection(level, games) }

private val DIACRITIC_MARKS = Regex("\\p{Mn}+")
private val WHITESPACE_RUN = Regex("\\s+")

/** Lower-cased with diacritics removed, so "pokemon" finds "Pokémon" and "ZOE" finds "Zoë". */
internal fun foldForSearch(text: String): String =
    java.text.Normalizer.normalize(text, java.text.Normalizer.Form.NFD)
        .replace(DIACRITIC_MARKS, "")
        .lowercase()

/**
 * The games whose name contains EVERY word of [query] (case- and accent-insensitive, any order), so
 * "witcher 3" finds "The Witcher 3: Wild Hunt". A blank query matches everything. [folded] maps an
 * appId to its [foldForSearch]ed name so typing doesn't re-normalise the whole library per keystroke.
 */
internal fun filterLibraryByQuery(
    games: List<SteamGame>,
    folded: Map<Int, String>,
    query: String,
): List<SteamGame> {
    val words = foldForSearch(query).trim().split(WHITESPACE_RUN).filter { it.isNotEmpty() }
    if (words.isEmpty()) return games
    return games.filter { g ->
        val name = folded[g.appId] ?: foldForSearch(g.name + " " + g.englishName)
        words.all { name.contains(it) }
    }
}

/** Steam's green / amber / red for a percent-positive score (semantic colours, deliberately not themed). */
private fun reviewColor(percent: Int): Color = when {
    percent >= 70 -> Color(0xFF4CAF50)
    percent >= 40 -> Color(0xFFFFC107)
    else -> Color(0xFFF44336)
}

// ── State ─────────────────────────────────────────────────────────────────────────────────────

/** Everything the Library tab and the Store tab's ownership check need, from one source of truth. */
class SteamLibraryState internal constructor(
    val games: List<SteamGame>,
    val isLoading: Boolean,
    val statusText: String,
    val steamStatus: SteamRepository.SteamStatus,
    /**
     * Fast membership test for the Store tab's Download / Add to Library / Not-owned decision.
     *
     * Built from the FULL [games] list and NEVER from the type-filtered display list. If this
     * followed the chip, selecting "Demos" would tell the Store tab the account owns nothing but
     * demos and every owned game in a rail would read "Not owned".
     *
     * Including demos here also fixes a pre-existing bug: an owned demo used to be filtered out of
     * the library entirely, so it showed as "Not owned" in Store rails.
     */
    val ownedAppIds: Set<Int>,
    val refresh: () -> Unit,
    val reload: () -> Unit,
    /**
     * [reload] without the status-line rewrite and the log line — for the Steam-rating backfill,
     * which re-reads the rows every second or so while ratings trickle in and must not clobber a
     * sync's "Fetching app records…" progress text.
     */
    val reloadQuiet: () -> Unit,
    val reconnect: () -> Unit,
)

/**
 * Library state bound to the live [SteamRepository]: re-reads the cached rows on every
 * `LibrarySynced` / resume, tracks the connection pill's status, and kicks a sync when the cache is
 * empty or older than four hours. Lifted verbatim from [SteamGamesActivity]'s Activity-level state
 * so both hosts share one behaviour.
 */
@Composable
fun rememberSteamLibrary(): SteamLibraryState {
    var games by remember { mutableStateOf<List<SteamGame>>(emptyList()) }
    var isLoading by remember { mutableStateOf(true) }
    var statusText by remember { mutableStateOf("Loading library…") }
    var steamStatus by remember {
        mutableStateOf(
            runCatching { SteamRepository.getInstance().status }
                .getOrDefault(SteamRepository.SteamStatus.OFFLINE),
        )
    }

    val appCtx = LocalContext.current.applicationContext

    val loadScope = rememberCoroutineScope()
    val loadGeneration = remember { java.util.concurrent.atomic.AtomicInteger() }

    fun showRows(loaded: List<SteamGame>, rowCount: Int, quiet: Boolean) {
        games = loaded
        isLoading = false
        if (quiet) return
        val demoCount = games.count { it.type == LibraryTypeFilter.TYPE_DEMO }
        if (games.isNotEmpty()) statusText = "${games.size - demoCount} games in library"
        StorefrontLog.i(
            StorefrontLog.LIBRARY,
            "loaded ${games.size} entry(s) from $rowCount cached row(s) — " +
                "${games.size - demoCount} game(s), $demoCount demo(s), " +
                "${games.count { it.isInstalled }} installed",
        )
    }

    // The cached rows and the review scores are database reads, and the ratings backfill repeats this
    // about every 1.5 s, so the rows are built off the main thread. A newer load supersedes an older one.
    fun loadRows(quiet: Boolean) {
        val repo = runCatching { SteamRepository.getInstance() }.getOrNull() ?: return
        val generation = loadGeneration.incrementAndGet()
        loadScope.launch {
            val loaded = withContext(Dispatchers.IO) {
                val rows = runCatching { repo.getCachedGameRows() }.getOrDefault(emptyList())
                val reviews = SteamReviewStore.all(appCtx)
                // The FULL launchable set — games (plus allowlisted appIds) AND demos. The type chip narrows
                // what is DISPLAYED; it must never narrow what is OWNED. Everything past this point,
                // ownedAppIds especially, is computed from this list.
                //
                // Demos have always arrived here with type == "demo" (the engine parses common.type from
                // appinfo); the old filter simply discarded them on this line.
                rows.size to rows
                    .map { SteamReviewStore.withReview(SteamGame.fromGameRow(it), reviews) }
                    .filter { LibraryTypeFilter.ALL.accepts(it) }
                    .sortedBy { it.name.lowercase() }
            }
            if (generation != loadGeneration.get()) return@launch
            showRows(loaded.second, loaded.first, quiet)
        }
    }

    val load: () -> Unit = { loadRows(quiet = false) }
    val loadQuiet: () -> Unit = { loadRows(quiet = true) }

    DisposableEffect(Unit) {
        val repo = runCatching { SteamRepository.getInstance() }.getOrNull()
        val listener = SteamRepository.SteamEventListener { event ->
            when {
                event.startsWith("LibraryProgress:") -> {
                    val parts = event.split(":")
                    val phase = parts.getOrNull(1)?.toIntOrNull() ?: 0
                    val count = parts.getOrNull(2)?.toIntOrNull() ?: 0
                    val total = parts.getOrNull(3)?.toIntOrNull() ?: 0
                    statusText = when {
                        phase == 0 -> "Syncing packages ($count)…"
                        phase == 2 && total > 0 -> "Fetching app records ($count/$total)…"
                        else -> "Fetching $count app records…"
                    }
                }
                event.startsWith("LibrarySynced:") -> {
                    StorefrontLog.i(StorefrontLog.LIBRARY, "library sync COMPLETED — re-reading cached rows")
                    // The snapshot's published artwork lands with the sync. Parsing it is a JSON
                    // walk over every owned app, so it goes on a worker rather than the event thread.
                    Thread({ SteamLibraryArt.refreshFromSnapshot(appCtx) }, "SteamArtRefresh")
                        .apply { isDaemon = true }.start()
                    // Games another Steam client installed into a library folder become "installed"
                    // here once the library rows exist (off-thread; re-reads when it found any).
                    SteamLibraryImport.importInstalledAsync(appCtx) { load() }
                    load()
                }
                event.startsWith("AccountSwitched:") -> {
                    // A different account is active: show what IT owns (the cached rows are filtered
                    // per account) until its own library sync lands.
                    StorefrontLog.i(StorefrontLog.LIBRARY, "account switched — re-reading cached rows")
                    statusText = "Syncing library…"
                    load()
                }
                event.startsWith("SteamStatus:") -> {
                    val name = event.substringAfter("SteamStatus:")
                    steamStatus = runCatching { SteamRepository.SteamStatus.valueOf(name) }
                        .getOrDefault(steamStatus)
                }
                event == "Disconnected" -> statusText = "Disconnected — reconnecting…"
                event == "Connected" -> {
                    val r = runCatching { SteamRepository.getInstance() }.getOrNull()
                    if (games.isEmpty() && r?.isLoggedIn == true) {
                        statusText = "Reconnected — syncing library…"
                        r.syncLibrary()
                    }
                }
            }
        }
        repo?.addListener(listener)
        onDispose { repo?.removeListener(listener) }
    }

    // Re-read on every resume — an install/uninstall done in the detail screen or the download
    // manager must be reflected when the user comes back.
    val lifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) {
                load()
                // Cheap (nothing to scan without a library folder) and single-flight; re-reads on a find.
                SteamLibraryImport.importInstalledAsync(appCtx) { load() }
            }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
    }

    LaunchedEffect(Unit) {
        // Restore the on-disk art mirror first so owned games render immediately (and offline),
        // then pull a fresh snapshot if the engine happens to be logged on.
        withContext(Dispatchers.IO) {
            SteamLibraryArt.init(appCtx)
            SteamLibraryArt.refreshFromSnapshot(appCtx)
        }
        load()
        val repo = runCatching { SteamRepository.getInstance() }.getOrNull() ?: return@LaunchedEffect
        if (!repo.isLoggedIn) return@LaunchedEffect
        val staleThresholdSec = 4 * 60 * 60L
        val elapsed = System.currentTimeMillis() / 1000L - repo.lastSyncTime
        if (games.isEmpty() || elapsed > staleThresholdSec) {
            statusText = if (games.isEmpty()) "Syncing library…" else "Refreshing library…"
            StorefrontLog.i(
                StorefrontLog.LIBRARY,
                "library sync KICKED (cached=${games.size}, ${elapsed}s since last sync)",
            )
            repo.syncLibrary()
        }
    }

    return SteamLibraryState(
        games = games,
        isLoading = isLoading,
        statusText = statusText,
        steamStatus = steamStatus,
        // From `games` (the full launchable set), not from any filtered view — see the field doc.
        ownedAppIds = remember(games) { games.mapTo(HashSet(games.size)) { it.appId } },
        refresh = {
            StorefrontLog.i(StorefrontLog.LIBRARY, "manual library refresh requested")
            runCatching { SteamRepository.getInstance().syncLibrary() }
                .onFailure { StorefrontLog.w(StorefrontLog.LIBRARY, "syncLibrary() failed to start", it) }
            Unit
        },
        reload = load,
        reloadQuiet = loadQuiet,
        reconnect = { runCatching { SteamRepository.getInstance().reconnectNow() } },
    )
}

// ── Screen ────────────────────────────────────────────────────────────────────────────────────

/**
 * The Library tab body. [wide] only affects density here — the grid is [GridCells.Adaptive], so
 * landscape gains columns from the same code rather than needing a second layout, and the detailed
 * list mode simply gets longer rows. All the modal flows (exe picker → container picker → result,
 * uninstall confirm/progress) moved here with the grid.
 */
@Composable
fun SteamLibraryTab(
    state: SteamLibraryState,
    wide: Boolean,
    viewMode: String,
    typeFilter: LibraryTypeFilter,
    onTypeFilter: (LibraryTypeFilter) -> Unit,
    query: String,
    onQuery: (String) -> Unit,
    sort: LibrarySort,
    onSort: (LibrarySort) -> Unit,
    onOpenApp: (Int) -> Unit,
    onMessage: (String) -> Unit,
    modifier: Modifier = Modifier,
) {
    val ctx = LocalContext.current
    val xmb = LocalStoreXmb.current
    val focusManager = LocalFocusManager.current
    // The chip narrows by type, the search by name, the sort orders what is left. All three only
    // affect what is drawn — state.ownedAppIds stays the full set, see its doc. [query] and [sort]
    // are hoisted into the host (like [typeFilter]) so they survive a tab switch and rotation.
    val byType = remember(state.games, typeFilter) { typeFilter.filter(state.games) }
    val foldedNames = remember(state.games) {
        state.games.associate { it.appId to foldForSearch(it.name + " " + it.englishName) }
    }
    // Installed games whose language (the app's, or their own pick) asks for files they do not have.
    val languageFilesCount by produceState(0, state.games) {
        value = withContext(Dispatchers.IO) {
            state.games.count { it.isInstalled && SteamGameLanguage.missingPack(it.appId, true) != null }
        }
    }
    var languageNoticeHidden by remember {
        mutableStateOf(runCatching { SteamPrefs.getLanguageNoticeDismissed() == StoreLang.steam() }.getOrDefault(false))
    }
    val shown = remember(byType, foldedNames, query, sort) {
        filterLibraryByQuery(byType, foldedNames, query).sortedWith(sort.comparator())
    }
    // Headers exist only in the rating sort, and are built from the already filtered + sorted list so
    // their counts always match what is on screen. null = A-Z, which shows no headers.
    val sections = remember(shown, sort) {
        if (sort == LibrarySort.RATING) buildRatingSections(shown) else null
    }
    val activity = ctx as? Activity

    // Steam user-review backfill. Feeds the rating sort and the rating line on every card, so it runs
    // whenever the tab is up and the library (or chip, or sort) changes — NOT per keystroke. The
    // effect is cancelled when the tab leaves composition; scores already saved are kept. The state
    // object is re-read through rememberUpdatedState because this effect outlives the composition
    // that launched it.
    val latestState by rememberUpdatedState(state)
    var ratingsLeft by remember { mutableStateOf(0) }
    val libraryKey = remember(state.games) { state.games.fold(0) { h, g -> h * 31 + g.appId } }
    LaunchedEffect(libraryKey, typeFilter, sort) {
        // What the chip is showing first, so what is on screen is rated before the rest.
        val firstIds = byType.mapTo(HashSet(byType.size)) { it.appId }
        val ordered = byType + state.games.filter { it.appId !in firstIds }
        ratingsLeft = SteamReviewScores.pending(ordered).size
        if (ratingsLeft == 0) return@LaunchedEffect
        try {
            SteamReviewScores.backfill(
                ordered,
                // After every saved batch: just the counter (cheap). The row reload below is
                // throttled by the backfill itself (about every 1.5 s) so a big library doesn't thrash.
                onChunk = { ratingsLeft = SteamReviewScores.pending(ordered).size },
            ) {
                latestState.reloadQuiet()
                ratingsLeft = SteamReviewScores.pending(ordered).size
            }
        } finally {
            ratingsLeft = 0
        }
    }

    var showExePicker by remember { mutableStateOf<SteamExePickerData?>(null) }
    var importing by remember { mutableStateOf(false) }
    var addToShortcuts by remember { mutableStateOf<AddToShortcutsRequest?>(null) }
    var addResult by remember { mutableStateOf<AddShortcutResult?>(null) }
    var uninstallingName by remember { mutableStateOf<String?>(null) }

    fun startAddToShortcuts(appId: Int, gameName: String, exePath: String, coverUrl: String?) {
        val a = activity ?: return
        StarLaunchBridge.loadContainers(a) { containers ->
            addToShortcuts = AddToShortcutsRequest(gameName, exePath, coverUrl, containers, appId)
        }
    }

    /** Installed-game launch: find the best .exe, then hand off to the add-to-shortcuts flow. */
    fun launchInstalled(game: SteamGame) {
        if (game.installDir.isEmpty()) {
            StorefrontLog.w(StorefrontLog.LIBRARY, "launch app ${game.appId} (${game.name}): installDir is EMPTY")
            onMessage("Install directory not set")
            return
        }
        val installDir = java.io.File(game.installDir)
        Thread {
            val exeFiles = mutableListOf<java.io.File>()
            AmazonLaunchHelper.collectExe(installDir, exeFiles)
            // Prefer the app's PUBLISHED portrait cover; the constructed URL is the fallback for
            // anything the snapshot doesn't carry.
            val coverUrl = SteamLibraryArt.libraryCapsule(game.appId)
                ?: "https://shared.steamstatic.com/store_item_assets/steam/apps/${game.appId}/library_600x900.jpg"
            val lowerTitle = game.name.lowercase()
            exeFiles.sortWith { a, b ->
                AmazonLaunchHelper.scoreExe(b, lowerTitle) - AmazonLaunchHelper.scoreExe(a, lowerTitle)
            }
            activity?.runOnUiThread {
                when {
                    exeFiles.isEmpty() -> {
                        StorefrontLog.w(
                            StorefrontLog.LIBRARY,
                            "launch app ${game.appId} (${game.name}): NO .exe under ${game.installDir}",
                        )
                        onMessage("No .exe found in install directory")
                    }
                    exeFiles.size == 1 -> startAddToShortcuts(game.appId, game.name, exeFiles[0].absolutePath, coverUrl)
                    else -> showExePicker =
                        SteamExePickerData(game.name, exeFiles.map { it.absolutePath }, coverUrl, game.appId)
                }
            }
        }.start()
    }

    fun uninstall(game: SteamGame) {
        uninstallingName = game.name
        // The shared keep rule (SteamLibraryFound.keepsClientFiles, the one every uninstall screen asks): a game another Steam client
        // installed keeps its folder and appmanifest.
        val imported = SteamLibraryFound.keepsClientFiles(ctx, game.appId, java.io.File(game.installDir))
        StoreUninstaller.runReporting(
            installDir = game.installDir,
            mark = { kept ->
                if (imported) SteamLibraryImport.releaseImported(ctx, game.appId)
                // The appmanifest lives in the game folder: only drop it when the folder itself goes.
                else if (!kept) SteamAppManifest.removeFor(game.installDir, game.appId)
                runCatching { SteamRepository.getInstance().database.markUninstalled(game.appId) }
                // The Downloads card goes with the DB row (as on the game page), or the durable library would keep it.
                com.winlator.star.store.download.StoreDownloadHooks.markUninstalled(
                    com.winlator.star.store.download.Store.STEAM, game.appId.toString())
                // The found record goes too, so the scan cannot re-seed the card; when imported, releaseImported's ignore
                // entry also keeps the import from marking it installed again.
                SteamLibraryFound.forget(ctx, game.appId)
            },
            // Another game (a demo / server sharing this installdir) still uses the folder, or it is not one this app created
            // (no OWNED marker in a steamapps library): keep it.
            keepFolder = {
                imported || !SteamInstallPaths.mayDeleteWholeFolder(java.io.File(game.installDir)) ||
                    SteamInstallPaths.folderSharedWithOtherGame(ctx.applicationContext, java.io.File(game.installDir), game.appId)
            },
        ) { ok, kept ->
            uninstallingName = null
            // A deleted folder's shortcuts all go with it; a kept/imported folder still holds its exes, so only the shortcuts
            // tagged with this game's id go (untagged / other-client ones stay).
            StoreShortcutCleanup.remove(ctx, com.winlator.star.store.download.Store.STEAM, game.appId.toString(), game.installDir, shortcutRemovalFor(ok, kept, imported))
            if (ok) StorefrontLog.i(StorefrontLog.LIBRARY, "uninstalled app ${game.appId} (${game.name})" + if (imported) ", files kept (another client's library)" else "")
            else StorefrontLog.w(StorefrontLog.LIBRARY, "uninstall INCOMPLETE for app ${game.appId} (${game.name}) — files remain at ${game.installDir}")
            onMessage(when {
                imported -> ctx.getString(R.string.steam_lib_uninstall_kept, game.name)
                // The folder was kept for safety (a library container, another game, or a folder this app did not
                // create): the record is gone, the files are not.
                ok && kept -> ctx.getString(R.string.xmb_dl_uninstall_files_kept, game.name)
                ok -> "${game.name} uninstalled"
                else -> "Couldn't fully remove ${game.name}"
            })
            state.reload()
        }
    }

    Column(modifier = modifier.fillMaxSize().background(MaterialTheme.colorScheme.background)) {
        val header = rememberXmbHeader()
        header.Header {
            // Search + sort + type chips. Landscape ("wide") has width to spare and height to save, so the
            // three share one row; portrait stacks the search row above the chips.
            val searchField: @Composable (Modifier) -> Unit = { fieldModifier ->
                CatalogSearchField(
                    query = query,
                    placeholder = stringResource(R.string.steam_libsearch_hint),
                    onQueryChange = onQuery,
                    onClear = { onQuery(""); focusManager.clearFocus() },
                    onSearch = { focusManager.clearFocus() },
                    modifier = fieldModifier,
                )
            }
            if (wide) {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = 14.dp, end = 8.dp, top = 6.dp, bottom = 6.dp)
                        .focusGroup(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    LibraryTypeChips(typeFilter, onTypeFilter) { importing = true }
                    searchField(Modifier.weight(1f))
                    LibrarySortButton(sort, onSort)
                    StoreViewButton()
                }
            } else {
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(start = 14.dp, end = 8.dp, top = 6.dp)
                        .focusGroup(),
                    verticalAlignment = Alignment.CenterVertically,
                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    searchField(Modifier.weight(1f))
                    LibrarySortButton(sort, onSort)
                    StoreViewButton()
                }
                // The chips are one short line, so they keep the same single row as before.
                Row(
                    modifier = Modifier
                        .fillMaxWidth()
                        .padding(horizontal = 14.dp, vertical = 8.dp)
                        .focusGroup(),
                ) { LibraryTypeChips(typeFilter, onTypeFilter) { importing = true } }
            }

            if (languageFilesCount > 0 && !languageNoticeHidden) {
                Row(
                    modifier = Modifier.fillMaxWidth().padding(start = 16.dp, end = 8.dp),
                    verticalAlignment = Alignment.CenterVertically,
                ) {
                    Text(
                        text = if (languageFilesCount == 1) "1 installed game has language files to download. Open it to download them."
                               else "$languageFilesCount installed games have language files to download. Open a game to download them.",
                        style = MaterialTheme.typography.labelSmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        modifier = Modifier.weight(1f),
                    )
                    TextButton(onClick = {
                        languageNoticeHidden = true
                        runCatching { SteamPrefs.setLanguageNoticeDismissed(StoreLang.steam()) }
                    }) { Text("OK") }
                }
            }

            // The rating sort is only as complete as the backfill: say so while it is still working,
            // so the unrated games sitting at the bottom don't read as a bug.
            if (sort == LibrarySort.RATING && ratingsLeft > 0) {
                Text(
                    text = stringResource(R.string.steam_libreview_loading, ratingsLeft),
                    style = MaterialTheme.typography.labelSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 2.dp),
                )
            }
        }

        Box(modifier = Modifier.weight(1f).fillMaxWidth()) {
            when {
                state.games.isEmpty() && !state.isLoading -> StoreNotice(
                    title = "No games yet",
                    body = "Nothing in this account's Steam library has synced yet. Pull a fresh sync " +
                        "with Refresh, or add a free game from the Store tab.",
                    actionLabel = "Refresh",
                    onAction = state.refresh,
                    modifier = Modifier.align(Alignment.Center),
                )

                // The library HAS entries and the search matches none of them (under the current
                // chip). Checked before the chip's own empty state so typing never reads as
                // "No demos in your library".
                shown.isEmpty() && !state.isLoading && query.isNotBlank() -> StoreNotice(
                    title = stringResource(R.string.steam_libsearch_empty_title),
                    body = if (typeFilter == LibraryTypeFilter.ALL) {
                        stringResource(R.string.steam_libsearch_empty_body, query.trim())
                    } else {
                        stringResource(R.string.steam_libsearch_empty_body_filtered, query.trim(), typeFilter.label)
                    },
                    actionLabel = stringResource(R.string.steam_libsearch_clear),
                    onAction = { onQuery("") },
                    modifier = Modifier.align(Alignment.Center),
                )

                // The library HAS entries, this chip just matches none of them — say which, rather
                // than showing an empty grid that looks like a failure.
                shown.isEmpty() && !state.isLoading -> StoreNotice(
                    title = typeFilter.emptyMessage(),
                    body = when (typeFilter) {
                        LibraryTypeFilter.DEMOS ->
                            "Demos you have installed from the Steam store will appear here."
                        LibraryTypeFilter.INSTALLED ->
                            "Games and demos you download from your library will appear here."
                        else ->
                            "Nothing in your library matches this filter."
                    },
                    actionLabel = if (typeFilter != LibraryTypeFilter.ALL) "Show all" else null,
                    onAction = if (typeFilter != LibraryTypeFilter.ALL) {
                        { onTypeFilter(LibraryTypeFilter.ALL) }
                    } else {
                        null
                    },
                    modifier = Modifier.align(Alignment.Center),
                )

                else -> LazyVerticalGrid(
                    state = header.trackedGridState(),
                    // Adaptive rather than a fixed count: 2 columns on a portrait phone, 4-6 across a
                    // handheld in landscape, from one declaration.
                    // XMB home: portrait covers, a bit smaller, with room for the focused one's pop.
                    columns = GridCells.Adaptive(minSize = storeGridCell(wide)),
                    modifier = Modifier.fillMaxSize().focusGroup(),
                    contentPadding = PaddingValues(start = 14.dp, end = 14.dp, top = 8.dp, bottom = 24.dp),
                    horizontalArrangement = Arrangement.spacedBy(12.dp),
                    verticalArrangement = Arrangement.spacedBy(12.dp),
                ) {
                    // The same card as every other store: a tap opens the game's page.
                    val card: @Composable (SteamGame) -> Unit = { game ->
                        StoreLibraryCard(
                            item = CatalogItem(
                                store = com.winlator.star.store.download.Store.STEAM,
                                id = game.appId.toString(),
                                title = game.name,
                                imageUrl = "https://shared.cloudflare.steamstatic.com/store_item_assets/steam/apps/${game.appId}/header.jpg",
                                tallImageUrl = steamTallArt(game.appId),
                            ),
                            installed = game.isInstalled,
                            onOpen = { onOpenApp(game.appId) },
                        )
                    }
                    if (sections == null) {
                        items(shown, key = { it.appId }) { game -> card(game) }
                    } else {
                        sections.forEach { section ->
                            // A header spans every column, so it always sits on its own full-width row.
                            item(
                                key = "section_${section.level}",
                                span = { GridItemSpan(maxLineSpan) },
                                contentType = "section",
                            ) { LibrarySectionHeader(section) }
                            items(section.games, key = { it.appId }) { game -> card(game) }
                        }
                    }
                }
            }

            if (state.isLoading && state.games.isEmpty()) {
                CircularProgressIndicator(
                    modifier = Modifier.align(Alignment.Center),
                    color = MaterialTheme.colorScheme.primary,
                )
            }

            if (importing) SteamImportGamesFlow(onClose = { importing = false })

            showExePicker?.let { data ->
                ExePickerDialog(
                    title = "Select executable for \"${data.gameName}\"",
                    candidates = data.candidates,
                    onDismiss = { showExePicker = null },
                    onSelected = { chosen ->
                        showExePicker = null
                        startAddToShortcuts(data.appId, data.gameName, chosen, data.coverUrl)
                    },
                )
            }

            addToShortcuts?.let { req ->
                ContainerPickerDialog(
                    gameName = req.gameName,
                    containers = req.containers,
                    onDismiss = { addToShortcuts = null },
                    onSelected = { container ->
                        addToShortcuts = null
                        val a = activity ?: return@ContainerPickerDialog
                        StarLaunchBridge.writeShortcutAsync(
                            a, container, req.gameName, req.exePath, req.coverUrl, req.appId,
                        ) { success, message ->
                            addResult = AddShortcutResult(req.gameName, success, message)
                        }
                    },
                )
            }

            addResult?.let { result ->
                AddResultDialog(
                    result = result,
                    onOpenShortcuts = {
                        addResult = null
                        activity?.let { openShortcutsScreen(it) }
                    },
                    onDismiss = { addResult = null },
                )
            }

            uninstallingName?.let { UninstallProgressDialog(it) }
        }
    }
}

// ── Header controls ───────────────────────────────────────────────────────────────────────────

/** The All / Games / Demos / Installed chips (the caller owns the surrounding row and focus group). */
@Composable
private fun LibraryTypeChips(
    typeFilter: LibraryTypeFilter,
    onTypeFilter: (LibraryTypeFilter) -> Unit,
    onImport: () -> Unit,
) {
    androidx.compose.runtime.LaunchedEffect(typeFilter) { if (typeFilter == LibraryTypeFilter.GAMES) onTypeFilter(LibraryTypeFilter.ALL) }
    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
        // All, Demos, Installed: the Games chip is gone (a saved Games choice shows as All).
        listOf(LibraryTypeFilter.ALL, LibraryTypeFilter.DEMOS, LibraryTypeFilter.INSTALLED).forEach { f ->
            StoreFilterChip(
                label = f.label,
                selected = typeFilter == f || (f == LibraryTypeFilter.ALL && typeFilter == LibraryTypeFilter.GAMES),
                onClick = { onTypeFilter(f) },
            )
        }
        // Game folders the user already has (a PC copy, another app, a backup) → installed without a full download.
        StoreFilterChip(label = "+ Import game library", selected = false, onClick = onImport)
    }
}

/**
 * Sort button: a 48dp icon button (focus ring for D-pad / controller) opening a small menu of the
 * [LibrarySort] options, the active one marked with a check. The content description names the
 * current sort so a screen reader doesn't have to open the menu to know it.
 */
@Composable
private fun LibrarySortButton(
    sort: LibrarySort,
    onSort: (LibrarySort) -> Unit,
) {
    var expanded by remember { mutableStateOf(false) }
    Box {
        IconButton(
            onClick = { expanded = true },
            modifier = Modifier.steamFocusRing(deckShape(24.dp)),
        ) {
            Icon(
                imageVector = Icons.Filled.Sort,
                contentDescription = stringResource(R.string.steam_libsort_cd, stringResource(sort.labelRes)),
                // Primary while a non-default sort is active, so it reads as "something is applied".
                tint = if (sort == LibrarySort.NAME) MaterialTheme.colorScheme.onSurfaceVariant
                else MaterialTheme.colorScheme.primary,
            )
        }
        DropdownMenu(expanded = expanded, onDismissRequest = { expanded = false }, modifier = Modifier.outlinedMenuCard()) {
            LibrarySort.entries.forEach { option ->
                DropdownMenuItem(
                    text = {
                        Column {
                            Text(stringResource(option.labelRes))
                            // The rule behind the groups, where the user picks the sort.
                            if (option == LibrarySort.RATING) {
                                Text(
                                    text = stringResource(
                                        R.string.steam_libsort_rating_hint,
                                        SteamReviewScores.MIN_RANKED_REVIEWS,
                                    ),
                                    style = MaterialTheme.typography.labelSmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                                )
                            }
                        }
                    },
                    trailingIcon = {
                        if (option == sort) {
                            Icon(
                                Icons.Filled.Check,
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                            )
                        }
                    },
                    onClick = {
                        expanded = false
                        onSort(option)
                    },
                )
            }
        }
    }
}

/**
 * The full-width title above one rating group: "Very Positive · 12" (Steam's own label and the
 * number of games shown under it), or the "not enough reviews" group. Plain text, so it takes no
 * focus — D-pad traversal runs from the last card of one group straight to the first of the next.
 */
@Composable
private fun LibrarySectionHeader(section: LibrarySection, modifier: Modifier = Modifier) {
    val title = if (section.level in RATING_LEVELS.indices) {
        RATING_LEVELS[section.level]
    } else {
        stringResource(R.string.steam_libsort_unranked, SteamReviewScores.MIN_RANKED_REVIEWS)
    }
    Text(
        text = stringResource(R.string.steam_libsort_section, title, section.games.size),
        style = MaterialTheme.typography.titleSmall,
        fontWeight = androidx.compose.ui.text.font.FontWeight.Bold,
        color = when (section.level) {
            in 0..3 -> Color(0xFF4CAF50)
            4 -> Color(0xFFFFC107)
            in 5..8 -> Color(0xFFF44336)
            else -> MaterialTheme.colorScheme.onSurfaceVariant
        },
        maxLines = 1,
        overflow = TextOverflow.Ellipsis,
        modifier = modifier.fillMaxWidth().padding(top = 6.dp, bottom = 2.dp),
    )
}

/**
 * "Very Positive · 92%" in Steam's green / amber / red, from the cached Steam user-review summary.
 * Draws nothing for an unrated game. Falls back to "92% positive" when Steam gave no label.
 */
@Composable
private fun LibraryRatingLine(game: SteamGame, modifier: Modifier = Modifier) {
    if (game.reviewPercent < 0) return
    Text(
        text = if (game.reviewDesc.isNotEmpty()) {
            stringResource(R.string.steam_libreview_label, game.reviewDesc, game.reviewPercent)
        } else {
            stringResource(R.string.steam_libreview_pct_only, game.reviewPercent)
        },
        style = MaterialTheme.typography.labelSmall,
        color = reviewColor(game.reviewPercent),
        maxLines = 1,
        overflow = TextOverflow.Ellipsis,
        modifier = modifier,
    )
}

// ── Cards ─────────────────────────────────────────────────────────────────────────────────────

/**
 * The prototype's library card: capsule art, name, and a single action — Download (opens the detail
 * screen, where the real download UI lives) or Play for an already-installed game.
 */
@Composable
private fun LibraryCapsuleCard(
    game: SteamGame,
    onOpen: () -> Unit,
    onAction: () -> Unit,
) {
    // XMB home: the 600x900 cover, name at its bottom; the review score shows only while it's focused.
    // Long-press plays an installed game, as the Play button does.
    if (LocalStoreXmb.current) {
        XmbStoreCover(
            art = listOfNotNull(steamTallArt(game.appId), game.headerUrl),
            title = game.name.ifEmpty { "App ${game.appId}" },
            onClick = onOpen,
            onLongClick = if (game.isInstalled) onAction else null,
            modifier = Modifier.fillMaxWidth(),
            status = if (game.isInstalled) "Installed" else null,
            focusDetail = if (game.reviewPercent < 0) null
                else if (game.reviewDesc.isNotEmpty()) stringResource(R.string.steam_libreview_label, game.reviewDesc, game.reviewPercent)
                else stringResource(R.string.steam_libreview_pct_only, game.reviewPercent),
        )
        return
    }
    val shape = deckShape(10.dp)
    Column(
        modifier = Modifier
            .fillMaxWidth()
            .steamFocusRing(shape)
            .xmbGlassCard(shape, xmbCardFill(MaterialTheme.colorScheme.surfaceContainer))
            .border(1.dp, xmbCardLine(MaterialTheme.colorScheme.outline), shape)
            .clickable(onClick = onOpen),
    ) {
        StoreCapsule(
            appId = game.appId,
            title = game.name.ifEmpty { "App ${game.appId}" },
            modifier = Modifier.fillMaxWidth(),
        )
        Column(
            modifier = Modifier
                .fillMaxWidth()
                .padding(horizontal = 9.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(7.dp),
        ) {
            Text(
                text = game.name.ifEmpty { "App ${game.appId}" },
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurface,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
            LibraryRatingLine(game)
            if (game.isInstalled) {
                Button(
                    onClick = onAction,
                    modifier = Modifier.fillMaxWidth().steamFocusRing(deckShape(7.dp)),
                    shape = deckShape(7.dp),
                    contentPadding = PaddingValues(horizontal = 8.dp, vertical = 2.dp),
                ) { Text("Play", style = MaterialTheme.typography.labelSmall, maxLines = 1) }
            } else {
                StoreActionButton(
                    action = StoreAction.Download,
                    onClick = onAction,
                    modifier = Modifier.fillMaxWidth(),
                    compact = true,
                )
            }
        }
    }
}

/**
 * The detailed list row — the original [SteamGamesActivity] `GameListItem`, moved. Kept because it
 * is the only surface carrying developer / genres / size / Metacritic and the Remove/Uninstall action.
 */
@Composable
private fun LibraryDetailRow(
    game: SteamGame,
    onClick: () -> Unit,
    onLaunch: () -> Unit,
    onUninstall: () -> Unit,
) {
    if (LocalStoreXmb.current) {
        LibraryDetailRowXmb(game, onClick, onLaunch, onUninstall)
        return
    }
    Card(
        onClick = onClick,
        modifier = Modifier
            .fillMaxWidth()
            .padding(horizontal = 16.dp, vertical = 6.dp)
            .steamFocusRing(deckShape(12.dp)),
        shape = deckShape(12.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceVariant),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
    ) {
        LibraryDetailBody(game, onClick, onLaunch, onUninstall)
    }
}

/**
 * XMB home: the detailed row as a glass panel. An installed game has buttons, so the whole row is ONE stop of the D-pad
 * (the highlight glides row to row); A enters its Details / Launch / Remove/Uninstall buttons and B comes back to the row. A game
 * without buttons is a plain row: highlighted whole, A opens it. Taps open it either way.
 */
@Composable
private fun LibraryDetailRowXmb(
    game: SteamGame,
    onClick: () -> Unit,
    onLaunch: () -> Unit,
    onUninstall: () -> Unit,
) {
    val shape = deckShape(12.dp)
    val cs = MaterialTheme.colorScheme
    // Room for the panel's shadow between the rows.
    val outer = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 12.dp)
    if (game.isInstalled) {
        XmbPanelCard(outer, onOpen = onClick) { LibraryDetailBody(game, onClick, onLaunch, onUninstall) }
    } else {
        val hl = rememberXmbHighlightItem()
        Box(
            outer
                .xmbRing(shape, hl)
                .xmbGlassCard(shape, xmbCardFill(cs.surfaceVariant))
                .border(1.dp, xmbCardLine(cs.outline), shape)
                .clickable(onClick = onClick),
        ) { XmbInk(hl) { LibraryDetailBody(game, onClick, onLaunch, onUninstall) } }
    }
}

/** The detailed row's content: cover, text lines and, for an installed game, its buttons ([LibraryDetailRow], [LibraryDetailRowXmb]). */
@Composable
private fun LibraryDetailBody(
    game: SteamGame,
    onOpen: () -> Unit,
    onLaunch: () -> Unit,
    onUninstall: () -> Unit,
) {
        val ctx = LocalContext.current.applicationContext
        // A game another Steam client installed is only removed from Bannerlator: its files stay. The cheap answer paints the first
        // frame; the disk/preference checks (keepsClientFiles) run off the main thread and then replace it.
        val initialKeepFiles = remember(game.appId, game.installDir, game.isInstalled) {
            game.isInstalled && (
                SteamLibraryImport.isImported(ctx, game.appId) ||
                    com.winlator.star.store.download.DownloadRegistry.get("STEAM:${game.appId}")?.found == true
            )
        }
        var keepFiles by remember(game.appId, game.installDir, game.isInstalled) { mutableStateOf(initialKeepFiles) }
        LaunchedEffect(game.appId, game.installDir, game.isInstalled) {
            keepFiles = if (!game.isInstalled) false else withContext(Dispatchers.IO) {
                SteamLibraryFound.keepsClientFiles(ctx, game.appId, java.io.File(game.installDir))
            }
        }
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth().padding(12.dp),
        ) {
            GameCoverArt(
                appId = game.appId,
                modifier = Modifier.size(width = 60.dp, height = 80.dp).clip(deckShape(6.dp)),
            )
            Spacer(Modifier.width(12.dp))
            Column(modifier = Modifier.weight(1f)) {
                Text(
                    text = game.name.ifEmpty { "App ${game.appId}" },
                    style = MaterialTheme.typography.bodyLarge,
                    color = MaterialTheme.colorScheme.onSurface,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                )
                if (game.developer.isNotEmpty()) MutedLine(game.developer)
                if (game.genres.isNotEmpty()) MutedLine(game.genres)
                if (game.sizeBytes > 0) MutedLine(fmtLibrarySize(game.sizeBytes))
                LibraryRatingLine(game)
                if (game.metacriticScore > 0) {
                    Text(
                        text = "Metacritic: ${game.metacriticScore}",
                        style = MaterialTheme.typography.bodySmall,
                        // Semantic review-score colours, deliberately not themed (unchanged).
                        color = when {
                            game.metacriticScore >= 75 -> Color(0xFF4CAF50)
                            game.metacriticScore >= 50 -> Color(0xFFFFC107)
                            else -> Color(0xFFF44336)
                        },
                    )
                }
                if (game.isInstalled) {
                    Text(
                        text = "● Installed",
                        style = MaterialTheme.typography.bodySmall,
                        color = Color(0xFF4CAF50), // semantic installed-green (unchanged)
                        modifier = Modifier.padding(top = 2.dp),
                    )
                    Spacer(Modifier.height(6.dp))
                    Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                        // Only in the XMB row (a group item): the way to open the game with a controller, as a tap does.
                        if (LocalXmbGroup.current != null) {
                            OutlinedButton(
                                onClick = onOpen,
                                shape = deckShape(8.dp),
                                modifier = Modifier.height(32.dp).steamFocusRing(deckShape(8.dp)).xmbInner(first = true),
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 2.dp),
                            ) { Text(stringResource(R.string.xmb_store_details), style = MaterialTheme.typography.labelSmall) }
                        }
                        Button(
                            onClick = onLaunch,
                            shape = deckShape(8.dp),
                            modifier = Modifier.height(32.dp).steamFocusRing(deckShape(8.dp)).xmbInner(),
                            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 2.dp),
                        ) { Text("Launch / Add", style = MaterialTheme.typography.labelSmall) }
                        OutlinedButton(
                            onClick = onUninstall,
                            shape = deckShape(8.dp),
                            colors = ButtonDefaults.outlinedButtonColors(
                                contentColor = MaterialTheme.colorScheme.error,
                            ),
                            modifier = Modifier.height(32.dp).steamFocusRing(deckShape(8.dp)).xmbInner(),
                            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 2.dp),
                        ) {
                            Text(
                                if (keepFiles) stringResource(R.string.dm_remove_library_card) else "Uninstall",
                                style = MaterialTheme.typography.labelSmall,
                            )
                        }
                    }
                }
            }
        }
}

@Composable
private fun MutedLine(text: String) {
    Text(
        text = text,
        style = MaterialTheme.typography.bodySmall,
        color = MaterialTheme.colorScheme.onSurfaceVariant,
        maxLines = 1,
        overflow = TextOverflow.Ellipsis,
    )
}

// ── Dialogs / helpers moved from SteamGamesActivity ───────────────────────────────────────────

internal data class SteamExePickerData(
    val gameName: String,
    val candidates: List<String>,
    val coverUrl: String,
    val appId: Int = 0,
)

@Composable
private fun ExePickerDialog(
    title: String,
    candidates: List<String>,
    onDismiss: () -> Unit,
    onSelected: (String) -> Unit,
) {
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(title) },
        text = {
            // Long lists (HL2's dozens of bin/*.exe SDK tools) must scroll or the game exe below
            // the fold is unreachable. Cap at ~half the screen so it fits in landscape too.
            val maxListHeight = (LocalConfiguration.current.screenHeightDp * 0.5f).dp
            Column(
                modifier = Modifier
                    .heightIn(max = maxListHeight)
                    .verticalScroll(rememberScrollState()),
            ) {
                candidates.forEach { path ->
                    val f = java.io.File(path)
                    val parent = f.parentFile
                    val label = if (parent != null) "${parent.name}/${f.name}" else f.name
                    TextButton(
                        onClick = { onSelected(path) },
                        modifier = Modifier.fillMaxWidth().steamFocusRing(deckShape(8.dp)),
                    ) { Text(label, modifier = Modifier.weight(1f)) }
                }
            }
        },
        confirmButton = {},
    )
}

internal fun fmtLibrarySize(bytes: Long): String = when {
    bytes >= 1_073_741_824L -> "%.1f GB".format(bytes / 1_073_741_824.0)
    bytes >= 1_048_576L -> "%.1f MB".format(bytes / 1_048_576.0)
    else -> "%.0f KB".format(bytes / 1024.0)
}

/** Sign-out confirmation, moved with the rest of the library chrome. */
@Composable
internal fun SteamSignOutDialog(
    onDismiss: () -> Unit,
    onConfirm: () -> Unit,
    onChangeAccount: () -> Unit,
) {
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("Sign out of Steam?") },
        text = { Text("Your saved login will be removed. You will need to sign in again.") },
        confirmButton = { TextButton(onClick = onConfirm) { Text("Sign Out") } },
        // "Change account" is the non-destructive way out: it keeps every saved login (this one too).
        dismissButton = {
            Row {
                TextButton(onClick = onChangeAccount) { Text(stringResource(R.string.steam_change_account)) }
                TextButton(onClick = onDismiss) { Text("Cancel") }
            }
        },
    )
}

/** Intent into the shared game-detail destination — the storefront's one "open a title" path. */
internal fun openSteamGameDetail(ctx: android.content.Context, appId: Int) {
    runCatching {
        ctx.startActivity(
            Intent(ctx, SteamGameDetailActivity::class.java)
                .putExtra(SteamGameDetailActivity.EXTRA_APP_ID, appId),
        )
    }
}
