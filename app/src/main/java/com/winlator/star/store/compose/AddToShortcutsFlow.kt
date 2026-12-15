package com.winlator.star.store.compose

import android.app.Activity
import android.content.Intent
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import com.winlator.star.ui.screens.OutlinedAlertDialog as AlertDialog
import com.winlator.star.ui.screens.OutlinedAlertDialog
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.res.painterResource
import androidx.compose.ui.unit.dp
import com.winlator.star.MainActivity
import com.winlator.star.R
import com.winlator.star.container.Container
import com.winlator.star.store.StarLaunchBridge
import com.winlator.star.ui.Screen
import com.winlator.star.ui.deck.rememberXmbHome
import com.winlator.star.ui.screens.XmbChoice
import com.winlator.star.ui.screens.XmbContainerPickerDialog
import com.winlator.star.ui.screens.XmbMessageDialog

/**
 * Shared Compose add-to-shortcuts flow for the store activities (Steam today):
 * StarLaunchBridge.loadContainers → [ContainerPickerDialog] →
 * StarLaunchBridge.writeShortcutAsync → [AddResultDialog].
 * Replaces the legacy android.app.AlertDialog picker + Toast results, which
 * clash with the M3 store screens (and the toasts render black-on-black on
 * this theme). Epic/GOG/Amazon still use the legacy path in StarLaunchBridge.
 */

/** State for the container picker step, held in a mutableStateOf by the caller. */
data class AddToShortcutsRequest(
    val gameName: String,
    val exePath: String,
    val coverUrl: String?,
    val containers: List<Container>,
    /** Steam appId stamped on the shortcut (0 = none). Without it Goldberg/SteamLite/cloud saves can't find the game. */
    val appId: Int = 0,
    /** Epic game data stamped on the shortcut (null = not an Epic game). Without it the game is launched without the Epic launch arguments. */
    val epic: StarLaunchBridge.EpicMeta? = null,
)

/** Outcome of writeShortcutAsync, held in a mutableStateOf by the caller. */
data class AddShortcutResult(
    val gameName: String,
    val success: Boolean,
    val message: String,
    /** An extra line under the success text (the Xbox store's not-installed entries say how to play them). */
    val note: String? = null,
)

/** M3 container picker matching the Containers screen list idiom. */
@Composable
fun ContainerPickerDialog(
    gameName: String,
    containers: List<Container>,
    onDismiss: () -> Unit,
    onSelected: (Container) -> Unit,
    /** An optional per-container note under its subtitle (e.g. the Xbox store's Proton advice); null = none. */
    note: (Container) -> String? = { null },
    /** The dialog title; null = "Add <game> to container". */
    title: String? = null,
    /** A thin line between the rows (not in the XMB interface, whose rows are cards). */
    dividers: Boolean = false,
) {
    // The XMB interface: option cards in an XMB dialog (same names, subtitles and notes as the stock rows below).
    if (rememberXmbHome()) {
        val choices = containers.map { container ->
            XmbChoice(
                title = container.name?.takeIf { it.isNotEmpty() } ?: "Container ${container.id}",
                subtitle = listOf(container.wineVersion.orEmpty(), container.screenSize.orEmpty())
                    .filter { it.isNotEmpty() }.joinToString(" · ").ifEmpty { null },
                note = note(container),
            )
        }
        XmbContainerPickerDialog(
            title = title ?: "Select container",
            subtitle = if (title == null) "Adding \"$gameName\"" else null,
            choices = choices,
            emptyText = "No containers yet — create one in the Containers screen first.",
            onPick = { index -> containers.getOrNull(index)?.let(onSelected) },
            onDismiss = onDismiss,
        )
        return
    }
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        title = { Text(title ?: "Add \"$gameName\" to container") },
        text = {
            if (containers.isEmpty()) {
                Text(
                    text = "No containers yet — create one in the Containers screen first.",
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            } else {
                Column(modifier = Modifier.verticalScroll(rememberScrollState())) {
                    containers.forEachIndexed { index, container ->
                        if (dividers && index > 0) androidx.compose.material3.HorizontalDivider(
                            thickness = 1.dp, color = MaterialTheme.colorScheme.outline.copy(alpha = 0.4f),
                        )
                        // Same name + wineVersion · resolution subtitle as ContainerItem.
                        val name = container.name?.takeIf { it.isNotEmpty() }
                            ?: "Container ${container.id}"
                        val subtitle = listOf(container.wineVersion.orEmpty(), container.screenSize.orEmpty())
                            .filter { it.isNotEmpty() }.joinToString(" · ")
                        Row(
                            verticalAlignment = Alignment.CenterVertically,
                            modifier = Modifier
                                .fillMaxWidth()
                                .clip(RoundedCornerShape(8.dp))
                                .clickable { onSelected(container) }
                                .padding(horizontal = 4.dp, vertical = 8.dp),
                        ) {
                            Icon(
                                painter = painterResource(R.drawable.icon_menu_container),
                                contentDescription = null,
                                tint = MaterialTheme.colorScheme.primary,
                                modifier = Modifier.size(24.dp),
                            )
                            Spacer(Modifier.width(12.dp))
                            Column {
                                Text(
                                    text = name,
                                    style = MaterialTheme.typography.bodyLarge,
                                    color = MaterialTheme.colorScheme.onSurface,
                                )
                                if (subtitle.isNotEmpty()) {
                                    Text(
                                        text = subtitle,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                    )
                                }
                                note(container)?.let {
                                    Text(text = it, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.tertiary)
                                }
                            }
                        }
                    }
                }
            }
        },
        confirmButton = {},
        dismissButton = {
            TextButton(onClick = onDismiss) { Text("Cancel") }
        },
    )
}

/** M3 outcome dialog for writeShortcutAsync. */
@Composable
fun AddResultDialog(
    result: AddShortcutResult,
    onOpenShortcuts: () -> Unit,
    onDismiss: () -> Unit,
) {
    if (rememberXmbHome()) {
        if (result.success) {
            XmbMessageDialog(
                title = "Added to Shortcuts",
                message = "\"${result.gameName}\" is ready in Shortcuts." + (result.note?.let { "\n\n$it" } ?: ""),
                confirmText = "Open Shortcuts",
                onConfirm = onOpenShortcuts,
                onDismiss = onDismiss,
                dismissText = "Close",
            )
        } else {
            XmbMessageDialog(
                title = "Couldn't add shortcut",
                message = result.message,
                confirmText = "OK",
                onConfirm = onDismiss,
                onDismiss = onDismiss,
            )
        }
        return
    }
    if (result.success) {
        OutlinedAlertDialog(
            onDismissRequest = onDismiss,
            title = { Text("Added to Shortcuts") },
            text = { Text("\"${result.gameName}\" is ready in Shortcuts." + (result.note?.let { "\n\n$it" } ?: "")) },
            confirmButton = {
                TextButton(onClick = onOpenShortcuts) { Text("Open Shortcuts") }
            },
            dismissButton = {
                TextButton(onClick = onDismiss) { Text("Close") }
            },
        )
    } else {
        OutlinedAlertDialog(
            onDismissRequest = onDismiss,
            title = { Text("Couldn't add shortcut") },
            text = { Text(result.message) },
            confirmButton = {
                TextButton(onClick = onDismiss) { Text("OK") }
            },
        )
    }
}

/**
 * Jumps back to the main app on the Shortcuts (Games) screen. CLEAR_TOP pops
 * the store activities off the task; SINGLE_TOP delivers the extra to the
 * existing MainActivity via onNewIntent, which navigates to the route.
 */
fun openShortcutsScreen(activity: Activity) {
    activity.startActivity(
        Intent(activity, MainActivity::class.java)
            .putExtra(MainActivity.EXTRA_OPEN_SCREEN, Screen.Games.route)
            .addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP),
    )
}
