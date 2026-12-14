package com.winlator.star.ui.deck

import androidx.compose.foundation.focusable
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
 * The in-game menu's Steam page for a Windows game with a Steam app id (Deck, Lab and XMB): its Steam achievements, the
 * Classic drawer's Steam tab (InGameSteamPage.kt SteamGameContent) on the same list. The count and a progress bar, then
 * one row per achievement: unlocked ones first with their date, then locked ones greyed out, hidden locked ones without
 * their text. Each row takes the controller's focus, so the d-pad scrolls the list.
 */
@Composable
internal fun SteamGamePage(state: XServerDrawerState) {
    val appId by state.steamAppId.collectAsState()
    val ach = rememberInGameAchievements(appId)
    IgSectionLabel(L("Achievements"))
    val message = steamPageMessage(ach)
    if (message != null) {
        IgCard { IgInfo(L(message)) }
        return
    }
    val lab = com.winlator.star.ui.theme.AppThemeState.simpleLook
    IgCard {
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
    }
    Spacer(Modifier.height(if (lab) 8.dp else 10.dp))
    IgCard {
        ach.list.forEachIndexed { i, a ->
            if (i > 0) IgDivider()
            AchievementRow(a)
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
