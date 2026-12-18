package com.winlator.star.ui.screens

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.widget.Toast
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.Stable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableLongStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.unit.dp
import com.winlator.star.R
import com.winlator.star.androidgames.AndroidGames
import com.winlator.star.container.Shortcut
import com.winlator.star.core.WinePath
import com.winlator.star.linux.LinuxShortcuts
import com.winlator.star.store.EaSupport
import com.winlator.star.store.GoldbergComponent
import com.winlator.star.store.GoldbergMode
import com.winlator.star.store.GoldbergPatcher
import com.winlator.star.store.SteamAccountLaunchDialog
import com.winlator.star.store.SteamAccountStore
import com.winlator.star.store.SteamDatabase
import com.winlator.star.store.SteamGameUpdater
import com.winlator.star.store.SteamHostComponent
import com.winlator.star.store.SteamLiteComponent
import com.winlator.star.store.SteamLoginActivity
import com.winlator.star.store.SteamPrefs
import com.winlator.star.store.SteamSessionManager
import com.winlator.star.store.UbisoftInstallerDownload
import com.winlator.star.store.UbisoftPendingLaunch
import com.winlator.star.store.UbisoftSupport
import com.winlator.star.store.steamscript.InstallScriptExecutor
import com.winlator.star.ui.DeckDialogBars
import com.winlator.star.ui.DeckDialogScaled
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import java.io.File

/** How long the shared Ubisoft check ([ShortcutLauncher.launchWithUbisoftGate]) may take before the game just launches. */
private const val UBISOFT_GATE_WAIT_MS = 4_000L

/** The download dialog's progress is redrawn at most this often (about four times a second). */
private const val UBISOFT_PROGRESS_STEP_MS = 250L

/**
 * A SteamLite (or Headless Steam when [appSteam]) launch held back by the Steam account check: [shortcut]
 * belongs to another saved account than the one signed in, to none of them, or ownership is not known yet
 * (no synced list) ([check]).
 */
internal data class AccountWarning(
    val shortcut: Shortcut,
    val check: SteamAccountStore.LaunchCheck.Warn,
    val appSteam: Boolean,
)

/**
 * The game-launch flow of the Games screen, lifted out of ShortcutsScreen so the Deck home launches
 * through the exact same path: EA checks, the launch-method sheet, the SteamLite pre-flight, Goldberg
 * patching, on-demand component downloads and the manual Steam update/verify runs.
 *
 * Hold one with [rememberShortcutLauncher], call [requestLaunch], and place [ShortcutLaunchDialogs]
 * in the same screen so its dialogs have somewhere to draw.
 */
@Stable
class ShortcutLauncher internal constructor(
    private val context: Context,
    private val activity: Activity,
    internal val eaScope: CoroutineScope,
) {
    // Steam launch-method popup (feature M3): the Steam-origin shortcut whose SteamLite-vs-Goldberg
    // chooser is open (null = closed). A Steam game routes through this before launching UNLESS it
    // already has a remembered choice (launchMode set + launchModeRemembered=="1").
    internal var launchChoiceFor by mutableStateOf<Shortcut?>(null)
    // EA support (see EaSupport): an EA title either needs its one-time EA Desktop setup, is unsupported
    // (Javelin anti-cheat), or launches straight through SteamLite with the EA chain armed.
    internal var eaSetupFor by mutableStateOf<Shortcut?>(null)
    internal var eaUnsupportedFor by mutableStateOf<Shortcut?>(null)
    internal var eaSetupBusy by mutableStateOf(false)
    // Ubisoft support (see UbisoftSupport): a Ubisoft title whose container has no Ubisoft Connect yet.
    internal var ubisoftSetupFor by mutableStateOf<Shortcut?>(null)
    internal var ubisoftSetupBusy by mutableStateOf(false)
    // The "download" variant of that dialog (a game, Epic or Steam, that bundles no installer or only a legacy one):
    // Ubisoft's own installer is fetched first. Progress in bytes (total 0 = connecting), a Cancel in flight, the last
    // failure to show, and the handle that aborts the transfer. The decision says why so the dialog can word it.
    internal var ubisoftSetupDownload by mutableStateOf(false)
    internal var ubisoftSetupDecision by mutableStateOf<UbisoftSupport.EpicDecision?>(null)
    internal var ubisoftDownloadDone by mutableLongStateOf(0L)
    internal var ubisoftDownloadTotal by mutableLongStateOf(0L)
    internal var ubisoftSetupCancelling by mutableStateOf(false)
    internal var ubisoftSetupError by mutableStateOf<String?>(null)
    private var ubisoftDownloadHandle: UbisoftInstallerDownload.Handle? = null
    // Who is waiting on this dialog when it was opened by [launchWithUbisoftGate] (a screen without its own launch flow):
    // what "Launch anyway" runs, and the screen's "I am done with this game" call. Both null for the Games tab's own flow.
    private var ubisoftProceed: (() -> Unit)? = null
    private var ubisoftOnClosed: (() -> Unit)? = null
    // A gate check is deciding (a second tap on the same screen must not start another one).
    private var ubisoftGateBusy = false
    // SteamLite launch pre-flight (session → network → cloud saves → update check, BEFORE the container opens):
    // the RealSteam game whose "Getting Steam ready" dialog is up (null = none). Every RealSteam
    // launch — the popup pick and a remembered pick — routes through it; Goldberg/Raw never do.
    internal var preflightFor by mutableStateOf<Shortcut?>(null)
    // Steam account check (see SteamAccountStore.launchAccountCheck): a SteamLite / Headless Steam launch
    // whose game belongs to a different saved account waits here, before its component download and
    // pre-flight, until the user switches, picks "Launch anyway" or closes it; a game no saved account
    // owns opens the NoOwner dialog, and one "Launch anyway" is remembered for that game. Goldberg/Raw
    // never use it.
    internal var accountWarning by mutableStateOf<AccountWarning?>(null)
    // An account check is running off the main thread: a launch request is ignored while ANY account check is pending.
    private var accountCheckPending by mutableStateOf(false)
    // Download-on-launch progress overlay: the game we're about to launch once its picked component
    // (SteamLite for RealSteam, or Goldberg) finishes downloading, plus a label + 0..1 fraction.
    // null target = nothing downloading.
    internal var componentDownloadFor by mutableStateOf<Shortcut?>(null)
    internal var componentDownloadLabel by mutableStateOf("")
    internal var componentDownloadProgress by mutableFloatStateOf(0f)
    // RealSteam manual maintenance (the launch popup's Verify / Update buttons — SteamLite roadmap #3):
    // the game whose maintenance run is in flight (null = none), its progress (<0 = indeterminate
    // "checking", 0..1 while working), a label, a dialog title, and the cancel handle. This is NO LONGER
    // on the launch path — update/verify are explicit now, so a run never launches the game.
    internal var steamUpdateFor by mutableStateOf<Shortcut?>(null)
    internal var steamUpdateProgress by mutableFloatStateOf(-1f)
    internal var steamUpdateLabel by mutableStateOf("")
    internal var steamUpdateTitle by mutableStateOf("")
    internal var steamUpdateHandle by mutableStateOf<SteamGameUpdater.UpdateHandle?>(null)
    // "Check for updates" is check-THEN-offer (never auto-applies): a cheap [checkForUpdate] probe runs
    // first, and when it finds a delta (or can't tell from cached data) this holds the game + its status so
    // the confirm dialog below can offer to apply it. null = no offer pending.
    internal var steamUpdateOffer by mutableStateOf<Pair<Shortcut, SteamGameUpdater.UpdateStatus>?>(null)

    // Manual RealSteam maintenance: run a delta [update] or a full "verify integrity" [verify] pass for the
    // game, reusing the shared progress modal. Standalone — it never launches the game; the outcome
    // surfaces as a toast. Cancellable via steamUpdateHandle (the modal's Cancel button).
    internal fun runSteamMaintenance(s: Shortcut, verify: Boolean) {
        val appId = steamAppIdOf(s)
        steamUpdateTitle = if (verify) "Verifying game files" else "Updating game"
        steamUpdateLabel = if (verify) "Verifying ${s.name}…" else "Checking ${s.name} for updates…"
        steamUpdateProgress = -1f
        steamUpdateFor = s
        val progress = SteamGameUpdater.ProgressCallback { frac, label ->
            steamUpdateProgress = frac; steamUpdateLabel = label
        }
        val done = SteamGameUpdater.DoneCallback { result, msg ->
            steamUpdateFor = null
            steamUpdateHandle = null
            // Every terminal result except a user cancel is worth a one-line toast (offline / failed /
            // "Files verified" / "Updated" / "Already up to date"). A launch never follows.
            if (result != SteamGameUpdater.Result.CANCELLED && msg.isNotBlank()) {
                Toast.makeText(context, msg, Toast.LENGTH_LONG).show()
            }
        }
        steamUpdateHandle =
            if (verify) SteamGameUpdater.verifyFiles(context, appId, progress, done)
            else SteamGameUpdater.updateNow(context, appId, progress, done)
    }

    // "Check for updates": a cheap, network-free [checkForUpdate] probe (shown in the shared progress modal
    // as the animated "Checking…" indeterminate phase), then BRANCH — we never auto-apply. Up-to-date /
    // not-installed just inform via a toast; an available (or can't-tell-offline) result opens the confirm
    // dialog, whose [Update now] / [Check online] hands off to runSteamMaintenance (the authoritative
    // updateNow pass). The onResult lands on the main thread (see checkForUpdate's doc).
    internal fun checkForUpdatesThenOffer(s: Shortcut) {
        val appId = steamAppIdOf(s)
        steamUpdateTitle = "Checking for updates"
        steamUpdateLabel = "Checking ${s.name}…"
        steamUpdateProgress = -1f   // opens in the animated indeterminate state, never a static 0%.
        steamUpdateFor = s
        steamUpdateHandle = SteamGameUpdater.checkForUpdate(context, appId) { status ->
            steamUpdateFor = null
            steamUpdateHandle = null
            when (status.state) {
                SteamGameUpdater.State.UP_TO_DATE -> {
                    val b = if (status.installedBuild > 0L) " (build ${status.installedBuild})" else ""
                    Toast.makeText(context, "${s.name} is up to date$b", Toast.LENGTH_LONG).show()
                }
                SteamGameUpdater.State.NOT_INSTALLED ->
                    Toast.makeText(context, "${s.name} isn't installed", Toast.LENGTH_LONG).show()
                SteamGameUpdater.State.UPDATE_AVAILABLE, SteamGameUpdater.State.UNKNOWN ->
                    steamUpdateOffer = s to status
            }
        }
    }

    // Goldberg (offline emulator) launch: persist the sub-mode, download the component on demand,
    // patch the install (resolved off-main from the Room steam_games row) and launch. Shared by the
    // popup's Goldberg pick and the pre-flight's "Launch with Goldberg" fallback.
    // gm == null means "the tier saved for this game", looked up with the app id resolved from the shortcut.
    internal fun launchWithGoldberg(s: Shortcut, gm: GoldbergMode?) {
        SteamPrefs.init(context)
        // GoldbergPatcher.applyForShortcutAsync resolves appId / install dir / exe from the shortcut
        // (extras, then the games DB and the exe path), stamps launchMode=Goldberg on it (so the
        // preflight / fail-card fallbacks really launch as Goldberg), applies the tier, and reports the
        // REAL result. A failure is shown to the user; the game still launches (unpatched) afterwards.
        val applyThenLaunch = {
            GoldbergPatcher.applyForShortcutAsync(context, s, gm) { ok, msg ->
                if (!ok) Toast.makeText(context, msg, Toast.LENGTH_LONG).show()
                launchShortcutNow(activity, s)
            }
        }
        if (!GoldbergComponent.isInstalled(context)) {
            componentDownloadFor = s
            componentDownloadLabel = "Steam Emulator (Goldberg)"
            componentDownloadProgress = 0f
            GoldbergComponent.downloadAsync(
                context,
                { f -> componentDownloadProgress = f },
                { ok, msg ->
                    componentDownloadFor = null
                    if (ok) applyThenLaunch()
                    else Toast.makeText(context, msg, Toast.LENGTH_LONG).show()
                },
            )
        } else applyThenLaunch()
    }

    // SteamLite (RealSteam) launch: ensure the SteamLite package is present (download on demand if
    // not), then open the pre-flight dialog — the session/cloud/update checks run THERE, in the
    // library, so a dead sign-in or a stale build is reported before the container ever opens.
    internal fun launchWithSteamLite(s: Shortcut, accountChecked: Boolean = false) {
        if (accountChecked) { steamLiteLaunchPastAccount(s); return }
        if (accountCheckPending) return
        accountCheckPending = true
        SteamAccountStore.launchAccountCheckAsync(context, steamAppIdOf(s)) { check ->
            accountCheckPending = false
            if (check is SteamAccountStore.LaunchCheck.Warn) accountWarning = AccountWarning(s, check, appSteam = false)
            else steamLiteLaunchPastAccount(s)
        }
    }

    private fun steamLiteLaunchPastAccount(s: Shortcut) {
        if (!SteamLiteComponent.isInstalled(context)) {
            componentDownloadFor = s
            componentDownloadLabel = "SteamLite (Real Steam / VAC)"
            componentDownloadProgress = 0f
            SteamLiteComponent.downloadAsync(
                context,
                { f -> componentDownloadProgress = f },
                { ok, msg ->
                    componentDownloadFor = null
                    if (ok) preflightFor = s
                    else Toast.makeText(context, msg, Toast.LENGTH_LONG).show()
                },
            )
        } else {
            preflightFor = s
        }
    }

    // App Steam launch (Option B): Valve's client set for the app's session host on demand (from
    // Valve's CDN), then the same pre-flight dialog — its client step checks Valve's manifest instead
    // of the SteamLite catalog (PreflightRequest.clientPackage, read off the shortcut's launchMode).
    internal fun launchWithAppSteam(s: Shortcut, accountChecked: Boolean = false) {
        if (accountChecked) { appSteamLaunchPastAccount(s); return }
        if (accountCheckPending) return
        accountCheckPending = true
        SteamAccountStore.launchAccountCheckAsync(context, steamAppIdOf(s)) { check ->
            accountCheckPending = false
            if (check is SteamAccountStore.LaunchCheck.Warn) accountWarning = AccountWarning(s, check, appSteam = true)
            else appSteamLaunchPastAccount(s)
        }
    }

    private fun appSteamLaunchPastAccount(s: Shortcut) {
        if (!SteamHostComponent.isInstalled(context)) {
            componentDownloadFor = s
            componentDownloadLabel = "Headless Steam (Valve Steam client)"
            componentDownloadProgress = 0f
            SteamHostComponent.downloadAsync(
                context,
                { f -> componentDownloadProgress = f },
                { ok, msg ->
                    componentDownloadFor = null
                    if (ok) preflightFor = s
                    else Toast.makeText(context, msg, Toast.LENGTH_LONG).show()
                },
            )
        } else {
            preflightFor = s
        }
    }

    // The single launch choke point for the game grid/list. Every game opens the source-adaptive
    // launch-method popup first (Steam → SteamLite/Goldberg/Raw; Epic/GOG/Custom → Raw-only), UNLESS the
    // user already picked a method AND ticked "Remember" for it — a remembered pick launches DIRECTLY via
    // launchShortcutNow (the launchMode extra is honored by the launch pipeline; "Raw" is a plain launch).
    // A remembered RealSteam pick still goes through the SteamLite pre-flight (it is the launch's
    // session check, not part of the method choice).
    // An Android game whose app has since been uninstalled: say so and offer to drop the entry.
    internal var androidMissingFor by mutableStateOf<Shortcut?>(null)

    // Android games open the normal Android way, as their own task — no container, no session.
    // A start counts as played, so they reach "Continue playing" like any other game.
    private fun launchAndroidGame(shortcut: Shortcut) {
        when (val r = AndroidGames.launch(context, shortcut)) {
            AndroidGames.LaunchResult.STARTED -> recordLastPlayed(shortcut)
            AndroidGames.LaunchResult.NOT_INSTALLED -> androidMissingFor = shortcut
            else -> AndroidGames.failureMessage(shortcut, r)?.let {
                Toast.makeText(context, it, Toast.LENGTH_SHORT).show()
            }
        }
    }

    /** Launch method "Stream" on an Xbox shortcut: Xbox Cloud Gaming, nothing starts in Wine. */
    fun streamXbox(shortcut: Shortcut) {
        // Streaming is playing: the game moves to the top of the recent order like any other launch.
        recordLastPlayed(shortcut)
        activity.startActivity(com.winlator.star.store.xbox.XboxCloudPlayerActivity.intent(activity,
            shortcut.getExtra("xboxProductId", ""), shortcut.name ?: ""))
    }

    fun requestLaunch(shortcut: Shortcut) {
        // A tap on Play takes over from a game still waiting for its Ubisoft Connect setup to start it (see UbisoftPendingLaunch).
        UbisoftPendingLaunch.clear(context)
        // Nothing about the launch-method popup (SteamLite/Goldberg/Raw) applies to an Android app.
        if (AndroidGames.isAndroidEntry(shortcut)) { launchAndroidGame(shortcut); return }
        // Mac games run in Machlator, straight on the phone: no container, no Wine, no launch method.
        if (com.winlator.star.macgames.MacGames.isMacEntry(shortcut)) {
            val problem = com.winlator.star.macgames.MacGames.launch(activity, shortcut)
            if (problem == null) recordLastPlayed(shortcut)
            else Toast.makeText(context, problem, Toast.LENGTH_LONG).show()
            return
        }
        // EA-published Steam titles have exactly one working path: the genuine client (SteamLite) via
        // EA Desktop's launcher chain. Skip the method popup, make sure the prefix is set up (wine-mono +
        // EA Desktop, one-time), and refuse titles that ship EA Javelin anti-cheat (kernel driver).
        if (isSteamOriginShortcut(shortcut)) {
            val ea = EaSupport.detectForShortcut(shortcut)
            if (ea != null) {
                if (ea.javelinAntiCheat) { eaUnsupportedFor = shortcut; return }
                // Persist: the launch pipeline re-reads the .desktop file, so an unsaved extra is a
                // plain Raw launch (device test #8 — the game started without the Steam client).
                shortcut.putExtra("launchMode", "RealSteam")
                shortcut.putExtra("launchModeRemembered", "1")
                shortcut.saveData()
                val installDir = EaSupport.installDirOf(shortcut)
                if (installDir == null) { launchWithSteamLite(shortcut); return }
                eaScope.launch {
                    val ready = withContext(Dispatchers.IO) {
                        try { EaSupport.prefixReady(context, shortcut.container, installDir) } catch (t: Throwable) { true }
                    }
                    if (ready) launchWithSteamLite(shortcut) else eaSetupFor = shortcut
                }
                return
            }
        }
        // Epic titles that need Ubisoft Connect (Assassin's Creed Syndicate...) and Ubisoft-published Steam titles
        // (Assassin's Creed IV...) start Ubisoft Connect themselves, so it has to be in the prefix first: the shared gate
        // offers the one-time setup, otherwise the normal launch flow carries on. A game stamped "not Ubisoft" (nearly
        // all Epic games) skips the gate without touching the disk once that stamp was re-checked in this app run; the
        // gate answers within a few seconds at most and a double tap does not open it twice.
        launchWithUbisoftGate(shortcut) { launchPastSetupChecks(shortcut) }
    }

    /**
     * Opens the Ubisoft Connect setup dialog for [shortcut]; [download] = Ubisoft's own current installer is fetched first
     * (the game has no installer, or only a legacy one), [decision] = why, for the wording.
     */
    private fun offerUbisoftSetup(
        shortcut: Shortcut, download: Boolean, decision: UbisoftSupport.EpicDecision? = null,
        proceed: (() -> Unit)? = null, onClosed: (() -> Unit)? = null,
    ) {
        ubisoftProceed = proceed
        ubisoftOnClosed = onClosed
        ubisoftSetupDownload = download
        ubisoftSetupDecision = decision
        ubisoftSetupError = null
        ubisoftSetupCancelling = false
        ubisoftDownloadDone = 0L
        ubisoftDownloadTotal = 0L
        ubisoftSetupFor = shortcut
    }

    /**
     * The Ubisoft Connect setup check, shared by [requestLaunch] and the screens that start a game without it (the Games
     * wall, "Open with" > Play from library): one check, one dialog, then [proceed] launches the game. Only a Ubisoft
     * candidate ([UbisoftSupport.gateKind], string tests) is looked at, off the main thread and for at most a few seconds;
     * every other game just gets [proceed] straight away, as it always did. FAIL-OPEN: an exception, a timeout, an
     * unanswerable check all mean [proceed]; the dialog's "Launch anyway" and a finished setup's automatic launch call
     * the raw launch, never this check again (the gate is this wrapper, not part of the launch itself). The screen must
     * also draw [ShortcutLaunchDialogs]; [onDone] is called once when the gate is finished with the game, whichever way
     * (launched, set up started, cancelled). A dialog-less entry (a pinned home-screen icon opening the session
     * directly) has no way to ask and is left alone.
     */
    fun launchWithUbisoftGate(shortcut: Shortcut, onDone: () -> Unit = {}, proceed: () -> Unit) {
        val kind = try {
            UbisoftPendingLaunch.clear(context)
            UbisoftSupport.gateKind(
                AndroidGames.isAndroidEntry(shortcut), UbisoftSupport.isEpicShortcut(shortcut), UbisoftSupport.epicStamp(shortcut),
                UbisoftSupport.epicStampRechecked(shortcut), isSteamOriginShortcut(shortcut),
            )
        } catch (t: Throwable) {
            UbisoftSupport.GateKind.NONE
        }
        if (kind == UbisoftSupport.GateKind.NONE) { proceed(); onDone(); return }
        if (ubisoftGateBusy || ubisoftSetupFor != null) return
        ubisoftGateBusy = true
        eaScope.launch {
            try {
                val decision = ubisoftGateDecision(shortcut, kind)
                if (decision.setup == UbisoftSupport.EpicSetup.NONE) { proceed(); onDone() }
                else offerUbisoftSetup(
                    shortcut, download = decision.setup == UbisoftSupport.EpicSetup.DOWNLOAD, decision = decision,
                    proceed = proceed, onClosed = onDone,
                )
            } finally {
                ubisoftGateBusy = false
            }
        }
    }

    /** [UbisoftSupport.epicSetupFor] / [UbisoftSupport.steamSetupFor] for [shortcut] off the main thread; no answer within [UBISOFT_GATE_WAIT_MS] (or a failure) = nothing to set up. */
    private suspend fun ubisoftGateDecision(shortcut: Shortcut, kind: UbisoftSupport.GateKind): UbisoftSupport.EpicDecision {
        val work = eaScope.async(Dispatchers.IO) {
            runCatching {
                if (kind == UbisoftSupport.GateKind.EPIC) UbisoftSupport.epicSetupFor(context, shortcut)
                else UbisoftSupport.steamSetupFor(shortcut)
            }.getOrDefault(UbisoftSupport.EpicDecision.NOT_APPLICABLE)
        }
        return withTimeoutOrNull(UBISOFT_GATE_WAIT_MS) { work.await() } ?: UbisoftSupport.EpicDecision.NOT_APPLICABLE
    }

    /** Closes the setup dialog and tells the screen that opened it through [launchWithUbisoftGate] (once). */
    internal fun closeUbisoftSetup() {
        val closed = ubisoftOnClosed
        ubisoftSetupFor = null
        ubisoftProceed = null
        ubisoftOnClosed = null
        closed?.invoke()
    }

    /**
     * The dialog's "Launch anyway": the opening screen's own launch when the dialog came from [launchWithUbisoftGate],
     * otherwise the Games tab flow's launch-method step. Neither goes through the setup check again.
     */
    internal fun ubisoftLaunchAnyway(s: Shortcut) {
        val proceed = ubisoftProceed
        val closed = ubisoftOnClosed
        ubisoftSetupFor = null
        ubisoftProceed = null
        ubisoftOnClosed = null
        if (proceed != null) proceed() else launchPastSetupChecks(s)
        closed?.invoke()
    }

    /**
     * The setup session for [s] was launched: remember the game so the app, once the session has ended and it is back,
     * starts it by itself ([resumePendingRelaunch]). Not called when the session did not start or the download was cancelled.
     */
    internal fun ubisoftSetupStarted(s: Shortcut) {
        UbisoftPendingLaunch.record(context, s.file.path)
    }

    /**
     * The dialog's "Download and set up": fetches Ubisoft's installer (off the main thread) and hands it to the setup
     * stage. A failure stays on the dialog so the user can retry or launch anyway; [cancelUbisoftDownload] aborts.
     */
    internal fun runUbisoftDownloadSetup(s: Shortcut) {
        val handle = UbisoftInstallerDownload.Handle()
        ubisoftDownloadHandle = handle
        ubisoftSetupBusy = true
        ubisoftSetupCancelling = false
        ubisoftSetupError = null
        ubisoftDownloadDone = 0L
        ubisoftDownloadTotal = 0L
        eaScope.launch {
            val problem = withContext(Dispatchers.IO) {
                var lastWriteMs = 0L
                try {
                    val failure = UbisoftSupport.startSetupWithDownload(context, s.container, handle) { done, total ->
                        // The state is read by the dialog on the main thread: a few updates a second are plenty.
                        val now = System.currentTimeMillis()
                        if (now - lastWriteMs >= UBISOFT_PROGRESS_STEP_MS || done == total) {
                            lastWriteMs = now
                            ubisoftDownloadDone = done
                            ubisoftDownloadTotal = total
                        }
                        // The screen went away mid-download: stop the transfer instead of finishing it unseen.
                        if (!isActive) handle.cancel()
                    }
                    // A null answer that was not a Cancel means the setup session was launched: the game starts when it is
                    // done. Recorded here, in the same block, so leaving the screen right after the launch cannot skip it.
                    if (failure == null && !handle.cancelled) ubisoftSetupStarted(s)
                    failure
                } catch (t: Throwable) {
                    android.util.Log.w("ShortcutsScreen", "Ubisoft download setup failed", t)
                    context.getString(R.string.ubisoft_setup_failed)
                }
            }
            ubisoftDownloadHandle = null
            ubisoftSetupBusy = false
            ubisoftSetupCancelling = false
            if (problem != null && !handle.cancelled) ubisoftSetupError = problem
            else closeUbisoftSetup()
        }
    }

    /** Cancel on the download dialog: aborts the transfer (the partial file is deleted); the dialog closes once it has stopped. */
    internal fun cancelUbisoftDownload() {
        ubisoftSetupCancelling = true
        ubisoftDownloadHandle?.cancel()
    }

    /** The rest of [requestLaunch] once EA / Ubisoft have had their say: the launch-method popup or the remembered pick. */
    internal fun launchPastSetupChecks(shortcut: Shortcut) {
        // The Linux runtime's own entry is not a Windows game: SteamLite, Goldberg and "Raw .exe"
        // all mean nothing for it, and the sheet was an extra tap on every single launch.
        if (LinuxShortcuts.isLinuxEntry(shortcut)) { launchShortcutNow(activity, shortcut); return }
        val remembered = shortcut.getExtra("launchMode", "").isNotEmpty() &&
            shortcut.getExtra("launchModeRemembered", "") == "1"
        when {
            remembered && shortcut.getExtra("launchMode", "") == "RealSteam" && isSteamOriginShortcut(shortcut) ->
                launchWithSteamLite(shortcut)
            remembered && shortcut.getExtra("launchMode", "") == "AppSteam" && isSteamOriginShortcut(shortcut) ->
                launchWithAppSteam(shortcut)
            // A remembered Goldberg pick re-applies the (idempotent) patch each launch: a Verify / Update,
            // a game update or a moved install can have put the original steam_api dll back.
            remembered && shortcut.getExtra("launchMode", "") == "Goldberg" && isSteamOriginShortcut(shortcut) -> {
                launchWithGoldberg(shortcut, null)
            }
            remembered && shortcut.getExtra("launchMode", "") == "Stream" && isXboxShortcut(shortcut) -> streamXbox(shortcut)
            // A not-installed Xbox entry has nothing to run yet: only a remembered Stream skips the choice.
            com.winlator.star.store.xbox.XboxCloudShortcuts.isNotInstalled(shortcut) -> launchChoiceFor = shortcut
            remembered -> launchShortcutNow(activity, shortcut)
            else -> launchChoiceFor = shortcut
        }
    }

    // A SteamLite launch that failed inside the container (the launch overlay's "Retry" / "Launch with Goldberg" buttons) records a pending relaunch before the session's normal exit restarts the app.
    // The library screen calls this once its list is loaded to re-enter the matching flow.
    fun resumePendingRelaunch(shortcuts: List<Shortcut>) {
        if (shortcuts.isEmpty()) return
        if (resumeUbisoftLaunch(shortcuts)) return
        val pending = SteamSessionManager.takePendingRelaunch(context) ?: return
        val s = shortcuts.firstOrNull { it.file.path == pending.shortcutPath } ?: return
        when (pending.mode) {
            SteamSessionManager.RelaunchMode.STEAMLITE -> {
                s.putExtra("launchMode", "RealSteam"); s.saveData()
                launchWithSteamLite(s)
            }
            SteamSessionManager.RelaunchMode.APPSTEAM -> launchWithAppSteam(s)
            SteamSessionManager.RelaunchMode.GOLDBERG -> launchWithGoldberg(s, null)
        }
    }

    /**
     * The Ubisoft Connect setup this app started from the dialog is over (its session ended and the app restarted, which
     * is how this runs): start the game it was for. The marker is read once and deleted first, so nothing starts twice.
     * Only when Connect is in the prefix now does the game go through [launchPastSetupChecks] (the launch-method popup, a
     * remembered mode, the SteamLite pre-flight; that entry skips the setup check, so it cannot ask again or loop);
     * otherwise nothing starts and the user is told. A marker from this same process (a session that may still be
     * running) or for a game not in [shortcuts] is left alone. Returns true when it took the marker.
     */
    private fun resumeUbisoftLaunch(shortcuts: List<Shortcut>): Boolean {
        val pending = UbisoftPendingLaunch.peek(context) ?: return false
        if (UbisoftPendingLaunch.recordedInThisProcess()) return false
        val s = shortcuts.firstOrNull { it.file.path == pending.shortcutPath } ?: return false
        UbisoftPendingLaunch.clear(context)
        val ageMs = System.currentTimeMillis() - pending.startedAt
        eaScope.launch {
            val installed = withContext(Dispatchers.IO) {
                runCatching { UbisoftSupport.launcherInstalled(s.container) }.getOrDefault(false)
            }
            when (UbisoftPendingLaunch.verdict(false, ageMs, installed)) {
                UbisoftPendingLaunch.Verdict.LAUNCH -> launchPastSetupChecks(s)
                UbisoftPendingLaunch.Verdict.NOT_FINISHED ->
                    Toast.makeText(context, context.getString(R.string.ubisoft_setup_unfinished, s.name ?: ""), Toast.LENGTH_LONG).show()
                UbisoftPendingLaunch.Verdict.WAIT, UbisoftPendingLaunch.Verdict.EXPIRED -> Unit
            }
        }
        return true
    }
}

@Composable
fun rememberShortcutLauncher(): ShortcutLauncher {
    val context = LocalContext.current
    val eaScope = rememberCoroutineScope()
    return remember(context) { ShortcutLauncher(context, context as Activity, eaScope) }
}

/**
 * Every dialog the launch flow can raise. Place it where the launching screen draws its own dialogs.
 * [onRemove] drops an entry from the Games list (the "isn't installed anymore" dialog's Remove).
 */
@Composable
fun ShortcutLaunchDialogs(launcher: ShortcutLauncher, onRemove: (Shortcut) -> Boolean) {
    val context = LocalContext.current
    val activity = context as Activity

    launcher.androidMissingFor?.let { s ->
        OutlinedAlertDialog(
            onDismissRequest = { launcher.androidMissingFor = null },
            title = { Text("${s.name} isn't installed anymore") },
            text = { Text("The app is no longer on this phone. Remove it from your Games list?") },
            confirmButton = {
                TextButton(onClick = {
                    launcher.androidMissingFor = null
                    val ok = onRemove(s)
                    Toast.makeText(
                        context,
                        if (ok) "Shortcut removed." else "Failed to remove shortcut.",
                        Toast.LENGTH_SHORT,
                    ).show()
                }) { Text("Remove") }
            },
            dismissButton = { TextButton(onClick = { launcher.androidMissingFor = null }) { Text("Keep") } },
        )
    }

    // Lab draws the EA and Ubisoft pop-ups as Lab panels (LabLaunchDialogs.kt): the same text, buttons and outcomes.
    val lab = com.winlator.star.ui.theme.AppThemeState.simpleLook

    // ── Steam launch-method popup (M3): SteamLite (real Steam / VAC) vs Goldberg (offline) ──────────
    if (lab) launcher.eaUnsupportedFor?.let { s -> com.winlator.star.ui.simple.LabEaUnsupportedDialog(s.name ?: "") { launcher.eaUnsupportedFor = null } }
    if (!lab) launcher.eaUnsupportedFor?.let { s ->
        AlertDialog(
            onDismissRequest = { launcher.eaUnsupportedFor = null },
            title = { Text("Not supported: EA anti-cheat") },
            text = {
                Text(
                    "\"${s.name}\" ships EA Javelin anti-cheat, which needs a Windows kernel driver. " +
                        "It cannot run under Wine on any Android emulator, so Bannerlator won't start the EA setup for it."
                )
            },
            confirmButton = { DeckDialogBars(); TextButton(onClick = { launcher.eaUnsupportedFor = null }) { Text("OK") } },
        )
    }
    // "Set up" on the EA question (Classic's and Lab's): one setup session that runs EA's installer.
    fun startEaSetup(s: Shortcut) {
        launcher.eaSetupBusy = true
        launcher.eaScope.launch {
            // Resolve with the SAME derivation that decided to show this dialog
            // (EaSupport.installDirOf): a legacy shortcut written before steamAppId was stamped
            // (pre-2026-08 downloads), or a drive-letter path the strict resolver can't map, used
            // to dead-end here with a misleading "install folder" toast (reported on NFS Heat, 3.0.7).
            val installDir = withContext(Dispatchers.IO) {
                runCatching { EaSupport.installDirOf(s) }.getOrNull()
            }
            val exe = withContext(Dispatchers.IO) {
                val resolved = runCatching { WinePath.resolveAndroidPath(s.container, s.path)?.absolutePath }.getOrNull()
                // runForShortcut locates the depot from the exe's steam_games/ segment, so prefer a
                // path inside the resolved depot when the direct mapping lacks that segment.
                resolved?.takeIf { InstallScriptExecutor.locateInstallDir(File(it)) != null }
                    ?: installDir?.let { File(it, s.path.replace('\\', '/').substringAfterLast('/')).absolutePath }
                    ?: resolved
            }
            val appId = withContext(Dispatchers.IO) {
                runCatching { EaSupport.resolveSteamAppId(s, installDir) }.getOrDefault(0)
            }
            if (exe != null && appId > 0) {
                withContext(Dispatchers.IO) {
                    try { InstallScriptExecutor.runForShortcut(context, s.container, appId, exe, true) }
                    catch (t: Throwable) { android.util.Log.w("ShortcutsScreen", "EA setup failed", t) }
                }
            } else {
                android.util.Log.w("ShortcutsScreen", "EA setup: cannot start for '${s.name}' — exe=$exe appId=$appId path='${s.path}' container=${s.container.id}")
                Toast.makeText(
                    context,
                    if (exe == null) "Couldn't locate the game's install folder (${s.path})"
                    else "Couldn't work out this game's Steam app id — re-add it from the Steam library",
                    Toast.LENGTH_LONG,
                ).show()
            }
            launcher.eaSetupBusy = false
            launcher.eaSetupFor = null
        }
    }
    if (lab) launcher.eaSetupFor?.let { s ->
        com.winlator.star.ui.simple.LabEaSetupDialog(s.name ?: "", busy = launcher.eaSetupBusy, onSetUp = { startEaSetup(s) }, onCancel = { launcher.eaSetupFor = null })
    }
    if (!lab) launcher.eaSetupFor?.let { s ->
        AlertDialog(
            onDismissRequest = { if (!launcher.eaSetupBusy) launcher.eaSetupFor = null },
            title = { Text("Set up EA Desktop") },
            text = {
                Text(
                    "\"${s.name}\" is an EA title: it launches through EA Desktop, which isn't installed in this " +
                        "container yet. Bannerlator will open one setup session (wine-mono first if the container " +
                        "lacks it) and run EA's installer — follow its prompts when it shows them. The session closes " +
                        "by itself when the installer finishes and the app comes back. Then launch the game again and " +
                        "sign in to EA when it asks. This happens once per container."
                )
            },
            confirmButton = {
                DeckDialogBars()
                DeckDialogScaled {
                    TextButton(enabled = !launcher.eaSetupBusy, onClick = { startEaSetup(s) }) { Text(if (launcher.eaSetupBusy) "Starting…" else "Set up") }
                }
            },
            dismissButton = { TextButton(enabled = !launcher.eaSetupBusy, onClick = { launcher.eaSetupFor = null }) { Text("Cancel") } },
        )
    }
    // The Ubisoft question's main button (Classic's and Lab's): download the installer first, or start the setup.
    fun confirmUbisoft(s: Shortcut, download: Boolean) {
        if (download) {
            launcher.runUbisoftDownloadSetup(s)
        } else {
            launcher.ubisoftSetupBusy = true
            launcher.eaScope.launch {
                val problem = withContext(Dispatchers.IO) {
                    try { UbisoftSupport.startSetup(context, s) }
                    catch (t: Throwable) {
                        android.util.Log.w("ShortcutsScreen", "Ubisoft setup failed", t)
                        context.getString(R.string.ubisoft_setup_failed)
                    }
                }
                // Launched: the game starts by itself once the setup session is over and the app is back.
                if (problem != null) Toast.makeText(context, problem, Toast.LENGTH_LONG).show()
                else launcher.ubisoftSetupStarted(s)
                launcher.ubisoftSetupBusy = false
                launcher.closeUbisoftSetup()
            }
        }
    }
    if (lab) launcher.ubisoftSetupFor?.let { s ->
        com.winlator.star.ui.simple.LabUbisoftSetupDialog(launcher, s) { confirmUbisoft(s, launcher.ubisoftSetupDownload) }
    }
    if (!lab) launcher.ubisoftSetupFor?.let { s ->
        val download = launcher.ubisoftSetupDownload
        val busy = launcher.ubisoftSetupBusy
        AlertDialog(
            onDismissRequest = { if (!busy) launcher.closeUbisoftSetup() },
            title = { Text(stringResource(R.string.ubisoft_setup_title)) },
            text = {
                Column {
                    val decision = launcher.ubisoftSetupDecision
                    if (download) Text(when (decision?.reason) {
                        UbisoftSupport.EpicSetupReason.LEGACY_BUNDLED ->
                            stringResource(R.string.ubisoft_download_legacy_message, s.name ?: "", UbisoftInstallerDownload.APPROX_MB)
                        else -> stringResource(R.string.ubisoft_download_message, s.name ?: "", UbisoftInstallerDownload.APPROX_MB)
                    })
                    else Text(stringResource(R.string.ubisoft_setup_message, s.name ?: ""))
                    if (download && busy) {
                        val done = launcher.ubisoftDownloadDone
                        val total = launcher.ubisoftDownloadTotal
                        Spacer(Modifier.height(12.dp))
                        if (total > 0L) {
                            LinearProgressIndicator(
                                progress = { (done.toFloat() / total).coerceIn(0f, 1f) },
                                modifier = Modifier.fillMaxWidth(),
                            )
                        } else {
                            LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                        }
                        Spacer(Modifier.height(8.dp))
                        Text(
                            if (total > 0L) stringResource(
                                R.string.ubisoft_download_progress,
                                (done / (1024 * 1024)).toInt(), (total / (1024 * 1024)).toInt(), (done * 100 / total).toInt(),
                            ) else stringResource(R.string.ubisoft_download_connecting),
                            style = MaterialTheme.typography.bodySmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                    launcher.ubisoftSetupError?.let { error ->
                        Spacer(Modifier.height(12.dp))
                        Text(error, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.error)
                    }
                }
            },
            confirmButton = {
                DeckDialogBars()
                DeckDialogScaled {
                    TextButton(enabled = !busy, onClick = { confirmUbisoft(s, download) }) {
                        Text(stringResource(when {
                            !busy -> if (download) R.string.ubisoft_download_confirm else R.string.ubisoft_setup_confirm
                            download -> R.string.ubisoft_download_downloading
                            else -> R.string.ubisoft_setup_starting
                        }))
                    }
                }
            },
            dismissButton = {
                Row {
                    TextButton(enabled = !busy, onClick = {
                        launcher.ubisoftLaunchAnyway(s)
                    }) { Text(stringResource(R.string.ubisoft_setup_launch_anyway)) }
                    // While the installer downloads, Cancel aborts the transfer; the dialog closes once it has stopped.
                    TextButton(enabled = !busy || (download && !launcher.ubisoftSetupCancelling), onClick = {
                        if (busy) launcher.cancelUbisoftDownload() else launcher.closeUbisoftSetup()
                    }) {
                        Text(stringResource(if (launcher.ubisoftSetupCancelling) R.string.ubisoft_download_cancelling else android.R.string.cancel))
                    }
                }
            },
        )
    }
    launcher.launchChoiceFor?.let { s ->
        val appId = steamAppIdOf(s)
        LaunchMethodSheet(
            shortcut = s,
            onDismiss = { launcher.launchChoiceFor = null },
            // Verify runs a full re-validate pass directly. "Check for updates" is check-THEN-offer: probe
            // first, then a confirm dialog lets the user choose to apply — it never auto-updates. Both
            // dismiss the sheet first (so no dialog is layered behind the ModalBottomSheet's window).
            onUpdateFiles = { launcher.launchChoiceFor = null; launcher.checkForUpdatesThenOffer(s) },
            onVerifyFiles = { launcher.launchChoiceFor = null; launcher.runSteamMaintenance(s, verify = true) },
            onLaunch = { mode, goldbergMode, remember, controllerPassthrough, vacLaunch, steamInput ->
                // Persist the choice on the shortcut's [Extra Data] so a remembered pick skips the popup
                // next time (contract literals: launchMode ∈ RealSteam/Goldberg/Raw, launchModeRemembered="1").
                s.putExtra("launchMode", mode)
                s.putExtra("launchModeRemembered", if (remember) "1" else "0")
                // Per-game "Controller passthrough" (read only on RealSteam launches; inert otherwise).
                s.putExtra("controllerPassthrough", if (controllerPassthrough) "1" else "0")
                // Per-game "Steam Input" (SteamLite only; the agent configures the client's controller layer).
                s.putExtra("steamInput", if (steamInput) "1" else "0")
                // Per-game "Requires secure (VAC) launch" override: "" = follow app-info detection, "1"/"0".
                s.putExtra("steamVacLaunch", vacLaunch)
                s.saveData()
                launcher.launchChoiceFor = null
                when (mode) {
                    "Goldberg" -> launcher.launchWithGoldberg(s, goldbergMode ?: GoldbergMode.REGULAR)
                    "AppSteam" -> launcher.launchWithAppSteam(s)
                    "Stream" -> launcher.streamXbox(s)
                    // Raw on a not-installed Xbox entry is Download: the game's store page installs it.
                    "Raw" -> if (com.winlator.star.store.xbox.XboxCloudShortcuts.isNotInstalled(s)) com.winlator.star.store.xbox.XboxCloudShortcuts.openDownload(activity, s) else {
                        // Raw: run the game's .exe directly with no Steam layer (Epic/GOG/Custom, or a
                        // Steam game the user chose to run raw). The launchMode="Raw" extra is inert to the
                        // launch pipeline (only "RealSteam" stages the agent), so this is a plain launch.
                        launchShortcutNow(activity, s)
                    }
                    else -> {
                        // RealSteam (SteamLite): SteamLite package on demand, then the pre-flight dialog
                        // (session → network → cloud saves → update check) and only then the container. Update/
                        // verify remain the popup's manual buttons; the pre-flight only OFFERS an update.
                        launcher.launchWithSteamLite(s)
                    }
                }
            },
        )
    }

    // ── Steam account check — before the SteamLite / Headless Steam launch goes on ──────────────────
    launcher.accountWarning?.let { w ->
        // Both "Launch anyway" and "Switch account and launch" (once the switch succeeded) go on with the
        // launch; the account was already checked. Only "Launch anyway" past "No account owns this game" is
        // a standing choice for that game: it is remembered so the dialog never asks again (an owning account
        // found later clears it). Switching account, or launching anyway past a mismatch, remembers nothing.
        val proceed = {
            launcher.accountWarning = null
            if (w.appSteam) launcher.launchWithAppSteam(w.shortcut, accountChecked = true)
            else launcher.launchWithSteamLite(w.shortcut, accountChecked = true)
        }
        SteamAccountLaunchDialog(
            check = w.check,
            onLaunchAnyway = {
                SteamAccountStore.rememberLaunchAnyway(context, w.check, steamAppIdOf(w.shortcut))
                proceed()
            },
            onSwitchedLaunch = proceed,
            onClose = { launcher.accountWarning = null },
        )
    }

    // ── SteamLite pre-flight ("Getting Steam ready") — runs BEFORE XServerDisplayActivity ──────────
    launcher.preflightFor?.let { s ->
        val appId = steamAppIdOf(s)
        val installDir = remember(s) {
            runCatching { SteamDatabase.getInstance(context).getGame(appId)?.installDir }.getOrNull().orEmpty()
        }
        val savePrefs = remember { context.getSharedPreferences("save_manager_prefs", Context.MODE_PRIVATE) }
        SteamPreflightDialog(
            shortcut = s,
            request = SteamSessionManager.PreflightRequest(
                appId = appId,
                installDir = installDir,
                gameName = s.name,
                pullCloudSaves = savePrefs.getBoolean("auto_download_steam_on_launch", true),
                clientPackage = if (s.getExtra("launchMode", "") == "AppSteam") SteamSessionManager.ClientPackage.APP_STEAM
                                else SteamSessionManager.ClientPackage.STEAMLITE,
            ),
            onLaunch = { launcher.preflightFor = null; launchShortcutNow(activity, s, preflightDone = true) },
            onDismiss = { launcher.preflightFor = null },
            onSignIn = {
                launcher.preflightFor = null
                context.startActivity(Intent(context, SteamLoginActivity::class.java))
            },
            onGoldberg = {
                launcher.preflightFor = null
                launcher.launchWithGoldberg(s, null)
            },
            onUpdate = { launcher.preflightFor = null; launcher.runSteamMaintenance(s, verify = false) },
        )
    }

    // Blocking progress dialog while the picked component downloads before launch (SteamLite / Goldberg).
    launcher.componentDownloadFor?.let {
        OutlinedAlertDialog(
            onDismissRequest = { /* keep up until the download finishes */ },
            containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
            title = { Text("Downloading ${launcher.componentDownloadLabel}", color = MaterialTheme.colorScheme.onSurface) },
            text = {
                Column {
                    LinearProgressIndicator(
                        progress = { launcher.componentDownloadProgress.coerceIn(0f, 1f) },
                        modifier = Modifier.fillMaxWidth(),
                        color = MaterialTheme.colorScheme.primary,
                        trackColor = MaterialTheme.colorScheme.surface,
                    )
                    Spacer(Modifier.height(8.dp))
                    Text(
                        "${(launcher.componentDownloadProgress.coerceIn(0f, 1f) * 100).toInt()}% — the game launches when this finishes.",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            },
            confirmButton = {},
        )
    }

    // RealSteam manual maintenance: progress while a user-triggered Update or Verify pass runs.
    // Cancellable — cancelling aborts the pass and stays in the library (a run never launches the game).
    launcher.steamUpdateFor?.let {
        OutlinedAlertDialog(
            onDismissRequest = { /* modal until it finishes or is cancelled */ },
            containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
            title = { Text(launcher.steamUpdateTitle, color = MaterialTheme.colorScheme.onSurface) },
            text = {
                Column {
                    if (launcher.steamUpdateProgress < 0f) {
                        LinearProgressIndicator(
                            modifier = Modifier.fillMaxWidth(),
                            color = MaterialTheme.colorScheme.primary,
                            trackColor = MaterialTheme.colorScheme.surface,
                        )
                    } else {
                        LinearProgressIndicator(
                            progress = { launcher.steamUpdateProgress.coerceIn(0f, 1f) },
                            modifier = Modifier.fillMaxWidth(),
                            color = MaterialTheme.colorScheme.primary,
                            trackColor = MaterialTheme.colorScheme.surface,
                        )
                    }
                    Spacer(Modifier.height(8.dp))
                    Text(
                        // Prefix a live "N%" once real download progress starts; the indeterminate
                        // "checking/setup" phase (fraction < 0) shows just the phase label.
                        if (launcher.steamUpdateProgress >= 0f)
                            "${(launcher.steamUpdateProgress.coerceIn(0f, 1f) * 100).toInt()}% — ${launcher.steamUpdateLabel}"
                        else launcher.steamUpdateLabel,
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                }
            },
            confirmButton = {
                TextButton(onClick = { launcher.steamUpdateHandle?.cancel() }) {
                    Text("Cancel", color = MaterialTheme.colorScheme.primary)
                }
            },
        )
    }

    // "Check for updates" outcome: a delta is (or might be) due — offer to apply it. Never auto-updates;
    // [Update now] / [Check online] runs the authoritative updateNow pass, [Later] / [Cancel] does nothing.
    launcher.steamUpdateOffer?.let { (s, status) ->
        val available = status.state == SteamGameUpdater.State.UPDATE_AVAILABLE
        OutlinedAlertDialog(
            onDismissRequest = { launcher.steamUpdateOffer = null },
            containerColor = MaterialTheme.colorScheme.surfaceContainerHigh,
            title = {
                Text(
                    if (available) "Update available" else "Check online?",
                    color = MaterialTheme.colorScheme.onSurface,
                )
            },
            text = {
                Text(
                    if (available) {
                        if (status.installedBuild > 0L && status.liveBuild > 0L)
                            "${s.name}: build ${status.installedBuild} → ${status.liveBuild}. Update now?"
                        else "A newer build of ${s.name} is available. Update now?"
                    } else {
                        "Couldn't check ${s.name} from cached data. Do an online check now " +
                            "(and update if it's behind)?"
                    },
                    style = MaterialTheme.typography.bodyMedium,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            },
            confirmButton = {
                TextButton(onClick = { launcher.steamUpdateOffer = null; launcher.runSteamMaintenance(s, verify = false) }) {
                    Text(if (available) "Update now" else "Check online", color = MaterialTheme.colorScheme.primary)
                }
            },
            dismissButton = {
                TextButton(onClick = { launcher.steamUpdateOffer = null }) {
                    Text(if (available) "Later" else "Cancel", color = MaterialTheme.colorScheme.onSurfaceVariant)
                }
            },
        )
    }
}
