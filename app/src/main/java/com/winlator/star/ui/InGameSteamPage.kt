package com.winlator.star.ui

import android.content.Context
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.foundation.focusable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.EmojiEvents
import androidx.compose.material.icons.filled.Lock
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.ColorFilter
import androidx.compose.ui.graphics.ColorMatrix
import androidx.compose.ui.graphics.Shape
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.Dp
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import coil.compose.AsyncImage
import com.winlator.star.store.SteamAchievement
import com.winlator.star.store.SteamAchievementStore
import com.winlator.star.store.SteamPrefs
import com.winlator.star.store.SteamRepository
import com.winlator.star.ui.simple.T
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Deferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.async
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import java.io.File
import java.text.DateFormat
import java.util.Date
import java.util.Locale

// ───── In-game Steam page: the running Windows game's Steam achievements ─────
// Bannerlator's own page, not Valve's overlay. The Deck, Lab and XMB in-game menus draw it as their Steam page
// (ui/deck/DeckInGameSteam.kt), the Classic drawer as its Steam tab (SteamGameContent below); both read
// rememberInGameAchievements. The game's Steam app id comes from the activity at launch (XServerDrawerState.steamAppId).
//
// The saved list (SteamAchievementStore.cached) shows at once, then the page reads Steam again with the app's own login
// (SteamAchievementStore.fetch). While a SteamLite game runs the app's own Steam session is down (the game's Steam holds
// the account), so the page stays on the saved list; for those games the activity reads the list at launch, before the
// session goes down (XServerDisplayActivity.startSteamGamePageLoad). Unlocks that popped the in-game pill during this
// run show as unlocked either way (SteamAchievementStore.sessionUnlocks).

/** One Steam read per game at a time, shared by the page and the launch. */
object InGameSteamAchievements {
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val running = HashMap<Int, Deferred<List<SteamAchievement>>>()

    /** The read under way for [appId], else a new one. Two reads at once would write the same icon files. */
    @Synchronized
    internal fun read(context: Context, appId: Int): Deferred<List<SteamAchievement>> {
        running[appId]?.takeIf { it.isActive }?.let { return it }
        val app = context.applicationContext
        return scope.async {
            try { SteamAchievementStore.fetch(app, appId) } catch (_: Throwable) { emptyList() }
        }.also { running[appId] = it }
    }

    /** Starts the read and returns at once (the launch of a SteamLite game, while the app's session is still up). */
    @JvmStatic
    fun prefetch(context: Context, appId: Int) {
        if (appId > 0) read(context, appId)
    }
}

internal enum class SteamPageStatus { LOADING, READY, IN_USE, NOT_SIGNED_IN, NONE, FAILED }

/** What the page shows: [list] in page order (unlocked newest first, then locked, then hidden locked ones). */
internal class SteamPageAchievements(val status: SteamPageStatus, val list: List<SteamAchievement>) {
    val done: Int = list.count { it.unlocked }
    val total: Int get() = list.size
}

/**
 * The game's achievements for the page. Reads Steam each time [active] turns true (the page opens), on an IO thread.
 * The Classic drawer stays composed while it is shut, so it passes whether the drawer is open.
 */
@Composable
internal fun rememberInGameAchievements(appId: Int, active: Boolean = true): SteamPageAchievements {
    val context = LocalContext.current
    var base by remember(appId) { mutableStateOf<List<SteamAchievement>>(emptyList()) }
    var status by remember(appId) { mutableStateOf(SteamPageStatus.LOADING) }
    val unlocks by SteamAchievementStore.sessionUnlocks.collectAsState()
    LaunchedEffect(appId, active) {
        if (appId <= 0 || !active) return@LaunchedEffect
        val app = context.applicationContext
        status = SteamPageStatus.LOADING
        val signedIn = withContext(Dispatchers.IO) {
            try { SteamPrefs.init(app); SteamPrefs.isLoggedIn } catch (_: Throwable) { false }
        }
        if (!signedIn) {
            base = emptyList()
            status = SteamPageStatus.NOT_SIGNED_IN
            return@LaunchedEffect
        }
        val saved = savedAchievements(app, appId)
        if (saved.isNotEmpty()) base = saved
        val repo = try { SteamRepository.getInstance() } catch (_: Throwable) { null }
        if (repo == null || repo.isSuspendedForRealSteam) {
            status = SteamPageStatus.IN_USE
            // The read started at launch may still be on its way in.
            repeat(15) {
                if (base.isNotEmpty()) return@LaunchedEffect
                delay(2000)
                base = savedAchievements(app, appId)
            }
            return@LaunchedEffect
        }
        val job = InGameSteamAchievements.read(app, appId)
        // A first read fetches every icon before it returns, but saves the list first: show that meanwhile.
        while (job.isActive && base.isEmpty()) {
            delay(1500)
            base = savedAchievements(app, appId)
        }
        val fresh = job.await()
        status = when {
            fresh.isNotEmpty() -> { base = fresh; SteamPageStatus.READY }
            base.isNotEmpty() -> SteamPageStatus.FAILED
            repo.isLoggedIn -> SteamPageStatus.NONE
            else -> SteamPageStatus.FAILED
        }
    }
    val list = remember(appId, base, unlocks) { pageOrder(appId, base, unlocks) }
    return SteamPageAchievements(status, list)
}

private suspend fun savedAchievements(app: Context, appId: Int): List<SteamAchievement> = withContext(Dispatchers.IO) {
    try { SteamAchievementStore.cached(app, appId) } catch (_: Throwable) { emptyList() }
}

private fun pageOrder(appId: Int, list: List<SteamAchievement>, unlocks: Map<String, Long>): List<SteamAchievement> {
    val merged = list.map { a ->
        if (a.unlocked) a
        else unlocks[SteamAchievementStore.sessionUnlockKey(appId, a.apiName)]?.let { a.copy(unlocked = true, unlockTimeSec = it) } ?: a
    }
    return merged.sortedWith(
        compareBy<SteamAchievement> { if (it.unlocked) 0 else if (it.hidden) 2 else 1 }
            .thenByDescending { if (it.unlocked) it.unlockTimeSec else 0L },
    )
}

/** The line shown in place of the list, or null while there is a list to show. English, drawn through L() by Lab. */
internal fun steamPageMessage(a: SteamPageAchievements): String? {
    if (a.status == SteamPageStatus.NOT_SIGNED_IN) return T("Not signed in to Steam.")
    if (a.list.isNotEmpty()) return null
    return when (a.status) {
        SteamPageStatus.LOADING -> T("Loading achievements…")
        SteamPageStatus.IN_USE -> T("Steam is in use by the game. Not loaded yet.")
        SteamPageStatus.NONE -> T("This game has no Steam achievements.")
        else -> T("Could not reach Steam.")
    }
}

/** A short note under the count while the list shown is not the fresh one. */
internal fun steamPageNote(a: SteamPageAchievements): String? = when (a.status) {
    SteamPageStatus.LOADING -> T("Updating…")
    SteamPageStatus.IN_USE -> T("Saved list. Steam is in use by the game.")
    SteamPageStatus.FAILED -> T("Saved list. Could not reach Steam.")
    else -> null
}

/** An unlock date in [locale]'s medium style, "" when unknown. */
internal fun achievementDate(sec: Long, locale: Locale): String {
    if (sec <= 0L) return ""
    return try { DateFormat.getDateInstance(DateFormat.MEDIUM, locale).format(Date(sec * 1000L)) } catch (_: Throwable) { "" }
}

/** The achievement's icon: colour when unlocked, the same icon greyed out when locked, a lock when hidden and locked. */
@Composable
internal fun AchievementIcon(a: SteamAchievement, size: Dp, shape: Shape) {
    val cs = MaterialTheme.colorScheme
    val hiddenLocked = a.hidden && !a.unlocked
    // Greying the colour icon is what the game page does too: Steam's own grey icons are less reliable.
    val model: Any? = if (hiddenLocked) null
        else a.localIconPath?.takeIf { it.isNotEmpty() }?.let { File(it) } ?: a.iconUrl.takeIf { it.isNotEmpty() }
    Box(contentAlignment = Alignment.Center, modifier = Modifier.size(size).clip(shape).background(cs.surfaceContainerHigh)) {
        if (model == null) {
            Icon(
                if (hiddenLocked) Icons.Filled.Lock else Icons.Filled.EmojiEvents,
                contentDescription = null,
                tint = cs.onSurfaceVariant,
                modifier = Modifier.size(size * 0.5f),
            )
        } else {
            AsyncImage(
                model = model,
                contentDescription = null,
                contentScale = ContentScale.Crop,
                alpha = if (a.unlocked) 1f else 0.55f,
                colorFilter = if (a.unlocked) null else ColorFilter.colorMatrix(ColorMatrix().apply { setToSaturation(0f) }),
                modifier = Modifier.fillMaxSize(),
            )
        }
    }
}

/** The count and progress bar above the list. */
@Composable
internal fun AchievementProgress(done: Int, total: Int, label: String, barHeight: Dp, fontFamily: FontFamily? = null) {
    val cs = MaterialTheme.colorScheme
    val pct = if (total > 0) Math.round(100.0 * done / total).toInt() else 0
    Column(Modifier.fillMaxWidth()) {
        Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
            Text(label, color = cs.onSurface, fontFamily = fontFamily, fontWeight = FontWeight.Bold, fontSize = 14.sp, modifier = Modifier.weight(1f))
            Text("$pct%", color = cs.onSurfaceVariant, fontFamily = fontFamily, fontWeight = FontWeight.Bold, fontSize = 13.sp)
        }
        Spacer(Modifier.height(6.dp))
        val track = RoundedCornerShape(50)
        Box(Modifier.fillMaxWidth().height(barHeight).clip(track).background(cs.surfaceContainerHighest)) {
            if (pct > 0) Box(Modifier.fillMaxHeight().fillMaxWidth(pct / 100f).clip(track).background(cs.primary))
        }
    }
}

// ───── Classic drawer: the Steam tab ─────

/** The Classic drawer's Steam tab: the same two sections (achievements, guides) in the drawer's own style, closed at first. */
@Composable
internal fun SteamGameContent(state: XServerDrawerState) {
    val cs = MaterialTheme.colorScheme
    val appId by state.steamAppId.collectAsState()
    val menuOpen by XServerDialogState.menuOpen.collectAsState()
    val ach = rememberInGameAchievements(appId, active = menuOpen)
    Text("Steam", fontSize = 18.sp, fontWeight = FontWeight.Bold, color = cs.onSurface)
    Spacer(Modifier.height(2.dp))
    Text("Steam achievements, guides and friends", color = cs.onSurfaceVariant, fontSize = 12.sp)
    Spacer(Modifier.height(8.dp))
    if (appId > 0) SteamGameSections(state, appId, ach, menuOpen)
    val friendsSource by com.winlator.star.store.InGameFriendsSource.state.collectAsState()
    var friendsOpen by remember(appId) { mutableStateOf(false) }
    if (friendsSource.tabVisible) {
        ClassicDropHeader("Friends", null, friendsOpen) { friendsOpen = !friendsOpen }
        // The roster scrolls by itself (a lazy list), so it gets a fixed height inside the drawer's scrolling column.
        if (friendsOpen) Box(Modifier.fillMaxWidth().height(420.dp)) { FriendsContent(state) }
    }
}

@Composable
private fun SteamGameSections(state: XServerDrawerState, appId: Int, ach: SteamPageAchievements, menuOpen: Boolean) {
    val cs = MaterialTheme.colorScheme
    var achOpen by remember(appId) { mutableStateOf(false) }
    var guidesOpen by remember(appId) { mutableStateOf(false) }
    val message = steamPageMessage(ach)
    ClassicDropHeader("Achievements", if (message == null && ach.total > 0) "${ach.done}/${ach.total}" else null, achOpen) { achOpen = !achOpen }
    if (achOpen) {
        if (message != null) Text(message, color = cs.onSurfaceVariant, fontSize = 13.sp, modifier = Modifier.padding(4.dp))
        else {
            AchievementProgress(ach.done, ach.total, "${ach.done} of ${ach.total} achievements", barHeight = 6.dp)
            steamPageNote(ach)?.let {
                Text(it, color = cs.onSurfaceVariant, fontSize = 11.sp, modifier = Modifier.padding(top = 4.dp))
            }
            Spacer(Modifier.height(6.dp))
            ach.list.forEach { a -> ClassicAchievementRow(a) }
        }
    }
    val (guides, guidesFailed) = rememberSteamGuides(appId, guidesOpen && menuOpen)
    var reading by remember { mutableStateOf<SteamGuide?>(null) }
    ClassicDropHeader("Guides", guides?.takeIf { it.isNotEmpty() }?.size?.toString(), guidesOpen) { guidesOpen = !guidesOpen }
    if (guidesOpen) {
        val info = when {
            guidesFailed -> "Steam could not be reached. Try again later."
            guides == null -> "Loading guides…"
            guides.isEmpty() -> "This game has no guides yet."
            else -> null
        }
        if (info != null) Text(info, color = cs.onSurfaceVariant, fontSize = 13.sp, modifier = Modifier.padding(4.dp))
        else guides?.forEach { g -> ClassicGuideRow(g) { reading = g } }
    }
    reading?.let { g -> SteamGuideReader(g) { reading = null } }
}

@Composable
private fun ClassicDropHeader(title: String, summary: String?, open: Boolean, onToggle: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .drawerItemFocus()
            .clickable(onClick = onToggle)
            .padding(horizontal = 4.dp, vertical = 10.dp),
    ) {
        Text(title, color = cs.onSurface, fontSize = 15.sp, fontWeight = FontWeight.Bold, modifier = Modifier.weight(1f))
        summary?.let { Text(it, color = cs.onSurfaceVariant, fontSize = 12.sp, modifier = Modifier.padding(end = 6.dp)) }
        Icon(if (open) Icons.Outlined.ExpandLess else Icons.Outlined.ExpandMore, contentDescription = null, tint = cs.onSurfaceVariant)
    }
}

@Composable
private fun ClassicGuideRow(g: SteamGuide, onOpen: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .drawerItemFocus()
            .clickable(onClick = onOpen)
            .padding(horizontal = 4.dp, vertical = 6.dp),
    ) {
        AsyncImage(
            model = g.image.ifEmpty { null },
            contentDescription = null,
            contentScale = ContentScale.Crop,
            modifier = Modifier.size(40.dp).clip(RoundedCornerShape(6.dp)).background(cs.surfaceVariant),
        )
        Spacer(Modifier.width(10.dp))
        Column(Modifier.weight(1f)) {
            Text(g.title, color = cs.onSurface, fontSize = 13.sp, fontWeight = FontWeight.SemiBold, maxLines = 2, overflow = TextOverflow.Ellipsis)
            val line = listOf(guideStars(g.stars), if (g.author.isNotEmpty()) "by ${g.author}" else "").filter { it.isNotEmpty() }.joinToString("  ")
            if (line.isNotEmpty()) Text(line, color = cs.onSurfaceVariant, fontSize = 11.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
    }
}

@Composable
private fun ClassicAchievementRow(a: SteamAchievement) {
    val cs = MaterialTheme.colorScheme
    val hiddenLocked = a.hidden && !a.unlocked
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .drawerItemFocus()
            .focusable()
            .padding(horizontal = 4.dp, vertical = 6.dp),
    ) {
        AchievementIcon(a, 36.dp, RoundedCornerShape(6.dp))
        Spacer(Modifier.width(10.dp))
        Column(Modifier.weight(1f)) {
            Text(
                if (hiddenLocked) "Hidden achievement" else a.displayName.ifEmpty { a.apiName },
                color = if (a.unlocked) cs.onSurface else cs.onSurfaceVariant,
                fontSize = 13.sp,
                fontWeight = FontWeight.SemiBold,
            )
            if (!hiddenLocked && a.description.isNotEmpty()) {
                Text(a.description, color = cs.onSurfaceVariant, fontSize = 11.sp, lineHeight = 14.sp)
            }
            if (a.unlocked) {
                val date = achievementDate(a.unlockTimeSec, Locale.getDefault())
                Text(if (date.isEmpty()) "Unlocked" else "Unlocked $date", color = cs.primary, fontSize = 10.5.sp)
            }
        }
    }
}
