package com.winlator.star.ui.deck

import androidx.compose.foundation.focusable
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.EmojiEvents
import androidx.compose.material.icons.outlined.ExpandLess
import androidx.compose.material.icons.outlined.ExpandMore
import androidx.compose.material.icons.outlined.People
import androidx.compose.foundation.layout.Box
import androidx.compose.material.icons.automirrored.filled.LibraryBooks
import androidx.compose.material3.Icon
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.text.style.TextOverflow
import coil.compose.AsyncImage
import com.winlator.star.ui.SteamGuide
import com.winlator.star.ui.SteamGuideReader
import com.winlator.star.ui.guideStars
import com.winlator.star.ui.rememberSteamGuides
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.winlator.star.store.SteamAchievement
import com.winlator.star.ui.AchievementIcon
import com.winlator.star.ui.AchievementProgress
import com.winlator.star.ui.XServerDrawerState
import com.winlator.star.ui.achievementDate
import com.winlator.star.ui.rememberInGameAchievements
import com.winlator.star.ui.simple.L
import com.winlator.star.ui.simple.LabLang
import com.winlator.star.ui.steamPageMessage
import com.winlator.star.ui.steamPageNote

/**
 * The in-game menu's Steam page for a Windows game with a Steam app id (Deck, Lab and XMB): two sections that start closed
 * and open on a tap or A. Achievements: the count and a progress bar, then one row per achievement (unlocked first with
 * their date, locked ones greyed out, hidden locked ones without their text), the Classic drawer's Steam tab
 * (InGameSteamPage.kt SteamGameContent) on the same list. Guides: the game's top-rated Steam community guides; one opens
 * to read over the game (SteamGuideReader). Each row takes the controller's focus, so the d-pad scrolls the page.
 */
@Composable
internal fun SteamGamePage(state: XServerDrawerState) {
    val appId by state.steamAppId.collectAsState()
    val ach = rememberInGameAchievements(appId)
    var achOpen by rememberSaveable(appId) { mutableStateOf(false) }
    var guidesOpen by rememberSaveable(appId) { mutableStateOf(false) }
    val lab = com.winlator.star.ui.theme.AppThemeState.simpleLook
    val message = steamPageMessage(ach)
    if (appId > 0) {
        IgCard {
            SteamDropHeader(Icons.Filled.EmojiEvents, L("Achievements"), if (message == null && ach.total > 0) "${ach.done}/${ach.total}" else null, achOpen) { achOpen = !achOpen }
            if (achOpen) {
                IgDivider()
                if (message != null) IgInfo(L(message))
                else {
                    Column(Modifier.fillMaxWidth().padding(horizontal = if (lab) 14.dp else 18.dp, vertical = if (lab) 10.dp else 14.dp)) {
                        AchievementProgress(ach.done, ach.total, L("%1\$s of %2\$s achievements", ach.done, ach.total), barHeight = if (lab) 5.dp else 7.dp, fontFamily = NunitoSansFamily)
                        steamPageNote(ach)?.let { note ->
                            Text(
                                L(note),
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                fontFamily = NunitoSansFamily,
                                fontSize = 12.5.sp,
                                modifier = Modifier.padding(top = 6.dp),
                            )
                        }
                    }
                    ach.list.forEach { a ->
                        IgDivider()
                        AchievementRow(a)
                    }
                }
            }
        }
        Spacer(Modifier.height(if (lab) 8.dp else 10.dp))
        val (guides, guidesFailed) = rememberSteamGuides(appId, guidesOpen)
        var reading by remember { mutableStateOf<SteamGuide?>(null) }
        IgCard {
            SteamDropHeader(Icons.AutoMirrored.Filled.LibraryBooks, L("Guides"), guides?.takeIf { it.isNotEmpty() }?.size?.toString(), guidesOpen) { guidesOpen = !guidesOpen }
            if (guidesOpen) {
                IgDivider()
                when {
                    guidesFailed -> IgInfo(L("Steam could not be reached. Try again later."))
                    guides == null -> IgInfo(L("Loading guides…"))
                    guides.isEmpty() -> IgInfo(L("This game has no guides yet."))
                    else -> guides.forEachIndexed { i, g ->
                        if (i > 0) IgDivider()
                        GuideRow(g) { reading = g }
                    }
                }
            }
        }
        Spacer(Modifier.height(if (lab) 8.dp else 10.dp))
        reading?.let { g -> SteamGuideReader(g) { reading = null } }
    }
    val friendsSource by com.winlator.star.store.InGameFriendsSource.state.collectAsState()
    var friendsOpen by rememberSaveable(appId) { mutableStateOf(false) }
    if (friendsSource.tabVisible) {
        val friends by com.winlator.star.store.SteamFriendsStore.friends.collectAsState()
        val unread by com.winlator.star.store.SteamFriendsStore.unread.collectAsState()
        val online = friends.count { it.presence == com.winlator.star.store.SteamFriendsStore.Presence.ONLINE || it.presence == com.winlator.star.store.SteamFriendsStore.Presence.IN_GAME || it.presence == com.winlator.star.store.SteamFriendsStore.Presence.AWAY }
        val unreadCount = unread.values.sum()
        val summary = when {
            !friendsSource.live -> null
            unreadCount > 0 -> L("%1\$s new", unreadCount)
            else -> L("%1\$s online", online)
        }
        IgCard {
            SteamDropHeader(Icons.Outlined.People, L("Friends"), summary, friendsOpen) { friendsOpen = !friendsOpen }
            if (friendsOpen) {
                IgDivider()
                // The roster scrolls by itself (a lazy list), so it gets a fixed height inside this scrolling page.
                Box(Modifier.fillMaxWidth().height(if (lab) 420.dp else 460.dp).padding(if (lab) 8.dp else 12.dp)) {
                    if (lab) LabFriendsPanel(state) else com.winlator.star.ui.FriendsContent(state)
                }
            }
        }
    }
}

/** A section's heading row: tap or A opens or closes it; [summary] stays visible while it is closed. */
@Composable
private fun SteamDropHeader(icon: ImageVector, title: String, summary: String?, open: Boolean, onToggle: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    val lab = com.winlator.star.ui.theme.AppThemeState.simpleLook
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .deckFocusRing(deckShape(12.dp), scaleTo = 1.01f)
            .clickable(onClick = onToggle)
            .heightIn(min = if (lab) 50.dp else 58.dp)
            .padding(horizontal = if (lab) 14.dp else 18.dp, vertical = 8.dp),
    ) {
        Icon(icon, contentDescription = null, tint = cs.onSurfaceVariant, modifier = Modifier.size(if (lab) 20.dp else 22.dp))
        Spacer(Modifier.width(if (lab) 10.dp else 14.dp))
        Text(title, color = cs.onSurface, fontFamily = NunitoSansFamily, fontWeight = FontWeight.Bold, fontSize = if (lab) 15.sp else 16.sp, modifier = Modifier.weight(1f))
        summary?.let { Text(it, color = cs.onSurfaceVariant, fontFamily = NunitoSansFamily, fontWeight = FontWeight.SemiBold, fontSize = 13.sp, modifier = Modifier.padding(end = 8.dp)) }
        Icon(if (open) Icons.Outlined.ExpandLess else Icons.Outlined.ExpandMore, contentDescription = null, tint = cs.onSurfaceVariant)
    }
}

@Composable
private fun GuideRow(g: SteamGuide, onOpen: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    val lab = com.winlator.star.ui.theme.AppThemeState.simpleLook
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .deckFocusRing(deckShape(12.dp), scaleTo = 1.01f)
            .clickable(onClick = onOpen)
            .heightIn(min = if (lab) 60.dp else 68.dp)
            .padding(horizontal = if (lab) 12.dp else 16.dp, vertical = if (lab) 7.dp else 10.dp),
    ) {
        AsyncImage(
            model = g.image.ifEmpty { null },
            contentDescription = null,
            contentScale = ContentScale.Crop,
            modifier = Modifier.size(if (lab) 48.dp else 54.dp).clip(deckShape(8.dp)).background(cs.surfaceVariant),
        )
        Spacer(Modifier.width(if (lab) 10.dp else 14.dp))
        Column(Modifier.weight(1f)) {
            Text(g.title, color = cs.onSurface, fontFamily = NunitoSansFamily, fontWeight = FontWeight.Bold, fontSize = if (lab) 14.5.sp else 15.5.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
            val by = if (g.author.isNotEmpty()) L("by %1\$s", g.author) else ""
            val line = listOf(guideStars(g.stars), by).filter { it.isNotEmpty() }.joinToString("  ")
            if (line.isNotEmpty()) Text(line, color = cs.onSurfaceVariant, fontFamily = NunitoSansFamily, fontSize = 12.5.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
    }
}

@Composable
private fun AchievementRow(a: SteamAchievement) {
    val cs = MaterialTheme.colorScheme
    val lab = com.winlator.star.ui.theme.AppThemeState.simpleLook
    val hiddenLocked = a.hidden && !a.unlocked
    val shape = deckShape(12.dp)
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .deckFocusRing(shape, scaleTo = 1.01f)
            .focusable()
            .heightIn(min = if (lab) 52.dp else 60.dp)
            .padding(horizontal = if (lab) 12.dp else 16.dp, vertical = if (lab) 7.dp else 10.dp),
    ) {
        AchievementIcon(a, if (lab) 38.dp else 44.dp, deckShape(8.dp))
        Spacer(Modifier.width(if (lab) 10.dp else 14.dp))
        Column(Modifier.weight(1f)) {
            Text(
                if (hiddenLocked) L("Hidden achievement") else a.displayName.ifEmpty { a.apiName },
                color = if (a.unlocked) cs.onSurface else cs.onSurfaceVariant,
                fontFamily = NunitoSansFamily,
                fontWeight = FontWeight.Bold,
                fontSize = if (lab) 14.5.sp else 15.5.sp,
            )
            if (!hiddenLocked && a.description.isNotEmpty()) {
                Text(
                    a.description,
                    color = cs.onSurfaceVariant,
                    fontFamily = NunitoSansFamily,
                    fontSize = if (lab) 12.5.sp else 13.5.sp,
                    lineHeight = if (lab) 16.sp else 18.sp,
                )
            }
            if (a.unlocked) {
                val date = achievementDate(a.unlockTimeSec, LabLang.current)
                Text(
                    if (date.isEmpty()) L("Unlocked") else L("Unlocked %1\$s", date),
                    color = cs.primary,
                    fontFamily = NunitoSansFamily,
                    fontWeight = FontWeight.SemiBold,
                    fontSize = 12.sp,
                )
            }
        }
    }
}
