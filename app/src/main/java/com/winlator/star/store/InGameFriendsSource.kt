package com.winlator.star.store

import android.content.Context
import android.util.Log
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch

/**
 * Which live Steam session feeds the in-game drawer's Friends tab, and whether the tab is shown at all.
 *
 * The tab renders straight off [SteamFriendsStore]'s flows (roster / unread / typing / chat) — the
 * store already routes a send through the agent relay while the app session is paused for a real-Steam
 * game, and through the engine otherwise. This object only answers the gate question the UI shouldn't
 * have to: is there a live source right now, and which one?
 *
 *  - [Kind.AGENT_RELAY]: SteamLite / RealSteam launch — the genuine client inside the container holds
 *    the account; agent p3b relays its friends + chat over [SteamAgentChannel] into
 *    [SteamAgentFriendsBridge]. Live once the bridge has a roster and the channel is up (the agent arms
 *    the relay ~5 s after the game is running, so the tab appears a few seconds after boot).
 *  - [Kind.APP_SESSION]: every other launch (Goldberg / Raw / plain exe) — the app's own CM session is
 *    not paused, so [SteamFriendsStore.isAvailable] is the whole test.
 *  - [Kind.RELAY_STOPPED]: the relay WAS live and then went away (`friends_relay off` or the channel
 *    dropped) — the tab stays, showing one "relay stopped" line instead of a stale/empty roster.
 *  - [Kind.OFF]: Friends/chat is off ([SteamPrefs.isSocialEnabled], read once in [arm]) but the app is
 *    signed in to Steam: the tab shows, with a button that turns it on ([turnOn]).
 *  - [Kind.STARTING]: just turned on during the game; a SteamLite game's agent was asked to start its
 *    relay now (agent p12 `friends_on`) and has [STARTING_WAIT_MS] to send the roster.
 *  - [Kind.NEXT_START]: turned on during this game, but its source did not come up (an older agent, or
 *    no agent channel): the tab says friends come at the next start.
 *  - [Kind.NONE]: no tab: not signed in to Steam, or no live source.
 *
 * Lifecycle is owned by XServerDisplayActivity: [arm] at launch, [setRealSteamLaunch] once the
 * RealSteam plan is (or isn't) armed, [onRelayVerdict] / [onRelayDropped] from the agent channel, and
 * [disarm] at teardown. Everything else recomputes itself from the store/bridge/repository state on any
 * roster push or repository event — every entry point is non-throwing and callable from any thread.
 */
object InGameFriendsSource {

    private const val TAG = "BH_INGAME_FRIENDS"

    enum class Kind { NONE, AGENT_RELAY, APP_SESSION, RELAY_STOPPED, OFF, STARTING, NEXT_START }

    data class State(val kind: Kind) {
        /** Show the Friends tab in the drawer rail at all. */
        val tabVisible: Boolean get() = kind != Kind.NONE
        /** A source is live: roster + chat are real. */
        val live: Boolean get() = kind == Kind.AGENT_RELAY || kind == Kind.APP_SESSION
    }

    /** One-line note shown in place of the list once the relay has gone away. */
    const val RELAY_STOPPED_TEXT = "Friends unavailable — Steam relay stopped"

    private val _state = MutableStateFlow(State(Kind.NONE))
    val state: StateFlow<State> = _state.asStateFlow()

    /** The friend whose thread the in-game tab has open (0 = the list). Survives the drawer closing. */
    private val _selectedFriendId = MutableStateFlow(0L)
    val selectedFriendId: StateFlow<Long> = _selectedFriendId.asStateFlow()
    fun selectFriend(id: Long) { _selectedFriendId.value = id }

    @Volatile private var armed = false
    @Volatile private var optedIn = false
    @Volatile private var realSteam = false
    @Volatile private var relayEverLive = false
    @Volatile private var relayVerdictOff = false
    @Volatile private var appSessionRefreshed = false
    @Volatile private var signedIn = false
    @Volatile private var turnedOnInGame = false
    @Volatile private var turnedOnAt = 0L
    private const val STARTING_WAIT_MS = 20_000L

    private val scope = CoroutineScope(Dispatchers.Main.immediate + SupervisorJob())
    private var watchJob: Job? = null
    private val repoListener = SteamRepository.SteamEventListener { poke() }

    /**
     * Start of a game launch. Reads the friends/chat opt-in ONCE (a mid-game flip in another surface
     * doesn't add/remove the tab), binds the store to a context (history persistence + notifier), and
     * begins watching for a source. [realSteamHint] = the shortcut asks for a RealSteam launch; it keeps
     * the app-session source from flashing up before the plan is armed and the session suspended, and
     * is confirmed or withdrawn by [setRealSteamLaunch] once staging has run.
     */
    fun arm(context: Context, realSteamHint: Boolean) {
        try {
            SteamFriendsStore.init(context)
            optedIn = try { SteamPrefs.isSocialEnabled(context) } catch (_: Throwable) { false }
            signedIn = try { SteamPrefs.init(context); SteamPrefs.isLoggedIn } catch (_: Throwable) { false }
            turnedOnInGame = false
            realSteam = realSteamHint
            relayEverLive = false
            relayVerdictOff = false
            appSessionRefreshed = false
            _selectedFriendId.value = 0L
            armed = true
            watchJob?.cancel()
            watchJob = scope.launch { SteamFriendsStore.friends.collect { poke() } }
            try { SteamRepository.getInstance().addListener(repoListener) } catch (_: Throwable) {}
            poke()
            Log.i(TAG, "armed (optedIn=$optedIn, realSteamHint=$realSteamHint)")
        } catch (t: Throwable) {
            Log.w(TAG, "arm failed", t)
        }
    }

    /**
     * The tab's "Turn on": Friends & chat on from now. A game started without it (a SteamLite game's relay is set up at
     * launch) shows friends from its next start; a game on the app's own session can pick them up now.
     */
    fun turnOn(context: Context) {
        try { SteamFriendsStore.setSocialEnabled(context.applicationContext, true) } catch (t: Throwable) { Log.w(TAG, "turn on failed", t) }
        optedIn = true
        turnedOnInGame = true
        turnedOnAt = android.os.SystemClock.elapsedRealtime()
        relayVerdictOff = false
        val asked = realSteam && try { SteamAgentFriendsBridge.requestRelayOn() } catch (_: Throwable) { false }
        Log.i(TAG, "turned on from the game (relay asked: $asked)")
        poke()
        // Re-check until the roster is in or the wait is over (the roster push itself also pokes).
        scope.launch { repeat((STARTING_WAIT_MS / 2000).toInt() + 1) { delay(2000); poke() } }
    }

    /** RealSteam staging finished: true = the plan is armed (relay source), false = fell back to a normal launch. */
    fun setRealSteamLaunch(v: Boolean) {
        realSteam = v
        poke()
    }

    /** Agent p3b `friends_relay{state}` verdict. */
    fun onRelayVerdict(live: Boolean) {
        relayVerdictOff = !live
        poke()
        // The roster snapshot lands around the same time as the verdict and may equal what the app
        // session already had (StateFlow dedups → no push to react to), so re-check a few times.
        if (live) scope.launch { repeat(4) { delay(2000); poke() } }
    }

    /** The agent channel went away (game exited / agent crashed). */
    fun onRelayDropped() {
        poke()
    }

    /** Game teardown: hide the tab, stop watching, leave any in-game thread. */
    fun disarm() {
        if (!armed) return
        armed = false
        watchJob?.cancel(); watchJob = null
        try { SteamRepository.getInstance().removeListener(repoListener) } catch (_: Throwable) {}
        if (_selectedFriendId.value != 0L) try { SteamFriendsStore.closeChat() } catch (_: Throwable) {}
        _selectedFriendId.value = 0L
        _state.value = State(Kind.NONE)
        Log.i(TAG, "disarmed")
    }

    /** Recompute the source from the live store / bridge / repository state. Safe from any thread. */
    fun poke() {
        try {
            val next = synchronized(this) { compute() }
            if (_state.value.kind != next) {
                _state.value = State(next)
                Log.i(TAG, "source -> $next")
            }
        } catch (t: Throwable) {
            Log.w(TAG, "poke failed", t)
        }
    }

    private fun compute(): Kind {
        if (!armed) return Kind.NONE
        if (!optedIn) return if (signedIn) Kind.OFF else Kind.NONE
        val repo = SteamRepository.getInstance()
        if (realSteam) {
            val relayUp = try { repo.isSuspendedForRealSteam && SteamAgentFriendsBridge.isLive() } catch (_: Throwable) { false }
            if (relayUp && !relayVerdictOff) { relayEverLive = true; return Kind.AGENT_RELAY }
            return if (relayEverLive) Kind.RELAY_STOPPED else if (turnedOnInGame) waitingKind() else Kind.NONE
        }
        if (try { !repo.isSuspendedForRealSteam && SteamFriendsStore.isAvailable() } catch (_: Throwable) { false }) {
            // First time the app session shows up as the source: pull the roster once, the same way the
            // full Friends screen does on open (guarded inside — opt-in + one online announce per session).
            if (!appSessionRefreshed) { appSessionRefreshed = true; SteamFriendsStore.refresh() }
            return Kind.APP_SESSION
        }
        return if (turnedOnInGame) waitingKind() else Kind.NONE
    }

    private fun waitingKind(): Kind =
        if (android.os.SystemClock.elapsedRealtime() - turnedOnAt < STARTING_WAIT_MS) Kind.STARTING else Kind.NEXT_START
}
