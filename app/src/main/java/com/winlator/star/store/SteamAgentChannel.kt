package com.winlator.star.store

import android.util.Log
import org.json.JSONObject
import java.io.BufferedReader
import java.io.InputStreamReader
import java.io.OutputStreamWriter
import java.net.InetAddress
import java.net.ServerSocket
import java.net.Socket
import java.util.concurrent.atomic.AtomicBoolean

/**
 * App side of the live SteamLite agent channel (Phase 1-C of docs/STEAM_RUST_ENGINE_PLAN.md).
 *
 * The in-container agent (`steam.exe`, built from `bl-wt-steam-vac/agent-src`) connects to
 * `127.0.0.1:<BL_AGENT_PORT>` — Wine loopback reaches the app process — and streams
 * newline-delimited JSON events; the app can send `{"cmd":"status"}` / `{"cmd":"logoff"}` back.
 * Schema (agent-src/AGENT_CHANNEL.md):
 *
 *  agent → app: `started{pid,appid,agent}`, `logged_in{steamid(masked),ms}`,
 *  `login_failed{eresult,reason}`, `appinfo{state}`, `launch_accepted`, `launch_refused{error,reason}`,
 *  `direct_exe{exe}`, `insecure_fallback{exe,reason,vac}` (p3b: `vac` = the WN_STEAM_VAC policy the
 *  app sent — false means the direct start costs the title nothing), `game_spawned{exe,pid,secure}`,
 *  `friends_relay{state:live|off,reason}` (p3b, ~5 s after the game is running),
 *  `session_lost`, `achievement{api}`, `game_exited{code,ms}`, `status{...}`, `shutdown{reason,code}`;
 *  agent p3 friends relay (BL_AGENT_FRIENDS=1): `friends{self,count,list[]}`, `persona{friend}`,
 *  `chat_in{sid,text,ts}`, `chat_typing{sid}`, `chat_sent{sid,ok}` — routed to
 *  [SteamAgentFriendsBridge], never logged and never kept in the event log (chat privacy);
 *  app → agent: `{"cmd":"chat_send","sid","text"}`, `{"cmd":"friends_refresh"}`.
 *
 * One channel per launch: [open] binds an ephemeral loopback port BEFORE the guest boots, the agent
 * connects once, [close] tears it down. Everything is best-effort — a shipped agent without the
 * feature simply never connects and the launch is unchanged (the activity then falls back to the
 * log-file inference it used before). The socket never carries the token; the agent masks the
 * SteamID. Every received line is also kept (bounded) for the SteamLite log collector.
 */
class SteamAgentChannel private constructor(private val server: ServerSocket) {

    /** Callbacks on the channel's reader thread — marshal to the UI yourself. */
    interface Listener {
        fun onAgentEvent(ev: String, obj: JSONObject)
        /** The agent connected (once) / went away (EOF, error or [close]). */
        fun onAgentConnected() {}
        fun onAgentDisconnected() {}
    }

    val port: Int get() = server.localPort

    @Volatile private var listener: Listener? = null
    /** Keep accepting after an agent goes away (container desktop: one agent per steam:// launch). */
    @Volatile private var persistent = false
    @Volatile private var client: Socket? = null
    @Volatile private var writer: OutputStreamWriter? = null
    private val closed = AtomicBoolean(false)
    private val connectedOnce = AtomicBoolean(false)

    /** Last state seen on the wire (for the overlay + diagnostics). */
    @Volatile var loggedIn: Boolean = false
        private set
    @Volatile var launchAccepted: Boolean = false
        private set
    @Volatile var gameSpawned: Boolean = false
        private set
    @Volatile var secure: Boolean? = null
        private set
    @Volatile var lastFailure: String? = null
    /** Region the agent reported seeding the genuine client with (`started`/`status`, agent ≥ p2). */
    @Volatile var agentRegion: String? = null
        private set
    /** Friends-relay verdict from the agent (`friends_relay`, agent ≥ p3b): "live" / "off (<reason>)"; null = not reported. */
    @Volatile var friendsRelay: String? = null
        private set
    val isConnected: Boolean get() = connectedOnce.get() && client != null

    /** Bounded copy of every event line received this launch, oldest first. */
    private val eventLog = ArrayDeque<String>()

    fun setListener(l: Listener?) { listener = l }

    fun eventLines(): List<String> = synchronized(eventLog) { eventLog.toList() }

    /** A command the app sent, kept in the event log (shared with the SteamLite log) so a missing reply can be traced. */
    fun noteSent(cmd: String, ok: Boolean) {
        synchronized(eventLog) {
            eventLog.addLast("app -> agent: $cmd (sent=$ok)")
            while (eventLog.size > MAX_EVENTS) eventLog.removeFirst()
        }
    }

    /** Send one command line to the agent. False when the agent isn't connected / write failed. */
    fun send(cmdJson: String): Boolean {
        val w = writer ?: return false
        return try {
            synchronized(w) { w.write(cmdJson); w.write("\n"); w.flush() }
            true
        } catch (t: Throwable) {
            Log.w(TAG, "send failed: ${t.message}")
            false
        }
    }

    fun requestStatus(): Boolean = send("{\"cmd\":\"status\"}")

    /** Ask the agent to log the in-game Steam session off (never kills the game). */
    fun requestLogoff(): Boolean = send("{\"cmd\":\"logoff\"}")

    fun close() {
        if (!closed.compareAndSet(false, true)) return
        try { client?.close() } catch (_: Throwable) {}
        try { server.close() } catch (_: Throwable) {}
        Log.i(TAG, "closed (port $port)")
    }

    private fun acceptLoop() {
        while (serveOne() && persistent && !closed.get()) { /* next agent */ }
        close()
    }

    /** Serve one agent connection; false when accepting failed (stop instead of spinning). */
    private fun serveOne(): Boolean {
        var accepted = false
        try {
            val s = server.accept()
            accepted = true
            if (closed.get()) { s.close(); return false }
            s.tcpNoDelay = true
            s.soTimeout = 0
            client = s
            writer = OutputStreamWriter(s.getOutputStream(), Charsets.UTF_8)
            connectedOnce.set(true)
            Log.i(TAG, "agent connected on port $port")
            try { listener?.onAgentConnected() } catch (t: Throwable) { Log.w(TAG, "listener threw", t) }
            BufferedReader(InputStreamReader(s.getInputStream(), Charsets.UTF_8)).use { r ->
                while (!closed.get()) {
                    val line = r.readLine() ?: break
                    if (line.isBlank()) continue
                    handleLine(line.trim())
                }
            }
        } catch (t: Throwable) {
            if (!closed.get()) Log.w(TAG, "accept/read ended: ${t.javaClass.simpleName}: ${t.message}")
        } finally {
            val hadClient = client != null
            client = null
            writer = null
            if (hadClient) {
                Log.i(TAG, "agent disconnected")
                try { listener?.onAgentDisconnected() } catch (t: Throwable) { Log.w(TAG, "listener threw", t) }
            }
        }
        return accepted
    }

    private fun handleLine(line: String) {
        val obj = try { JSONObject(line) } catch (_: Throwable) {
            Log.w(TAG, "unparseable line (${line.length} chars)"); return
        }
        val ev = obj.optString("ev", "")
        if (ev.isEmpty()) return
        // Friends relay events carry friend SteamIDs and chat bodies: hand them to the bridge and
        // keep only a body-free marker in the event log (the SteamLite bundle reads that log).
        if (ev in FRIENDS_EVENTS) {
            synchronized(eventLog) {
                eventLog.addLast("{\"ev\":\"$ev\"}")
                while (eventLog.size > MAX_EVENTS) eventLog.removeFirst()
            }
            try { SteamAgentFriendsBridge.onEvent(ev, obj) } catch (t: Throwable) { Log.w(TAG, "friends bridge threw", t) }
            return
        }
        synchronized(eventLog) {
            eventLog.addLast(line)
            while (eventLog.size > MAX_EVENTS) eventLog.removeFirst()
        }
        // Region the agent seeded the genuine client with (`started` / `status` events, agent ≥ p2).
        if (obj.has("region")) agentRegion = obj.optString("region", "")
        when (ev) {
            "logged_in" -> loggedIn = true
            "session_lost" -> loggedIn = false
            "login_failed" -> lastFailure = "login_failed eresult=${obj.optInt("eresult", 0)} ${obj.optString("reason", "")}"
            "launch_accepted" -> launchAccepted = true
            "launch_refused" -> lastFailure = "launch_refused error=${obj.optInt("error", -1)} ${obj.optString("reason", "")}"
            "insecure_fallback" -> {
                secure = false
                // vac:false = the title never needed a Steam-owned launch — a plain direct start, not a failure.
                val vac = obj.optBoolean("vac", true)
                lastFailure = if (vac) "insecure_fallback ${obj.optString("reason", "")}" else lastFailure
            }
            "friends_relay" -> {
                val st = obj.optString("state", "")
                friendsRelay = if (st == "live") "live" else "off (${obj.optString("reason", "")})"
            }
            "direct_exe" -> secure = false
            "game_spawned" -> { gameSpawned = true; secure = obj.optBoolean("secure", false) }
            "game_exited" -> gameSpawned = false
        }
        // The line never carries a token; the SteamID is already masked by the agent.
        Log.i(TAG, "agent: $line")
        try { listener?.onAgentEvent(ev, obj) } catch (t: Throwable) { Log.w(TAG, "listener threw", t) }
    }

    companion object {
        private const val TAG = "BH_STEAM_AGENT"
        private const val MAX_EVENTS = 400
        /** Agent p3 friends-relay events (see [SteamAgentFriendsBridge]); never logged verbatim. */
        private val FRIENDS_EVENTS = setOf("friends", "persona", "chat_in", "chat_typing", "chat_sent")

        /**
         * Bind an ephemeral loopback port and start accepting: one client, or one after another when
         * [persistent]. Null on failure.
         */
        @JvmOverloads
        fun open(listener: Listener?, persistent: Boolean = false): SteamAgentChannel? {
            return try {
                // Bind the IPv4 loopback explicitly: on Android getLoopbackAddress() is ::1, and the
                // agent (Wine winsock, AF_INET) connects to 127.0.0.1 — an IPv6-only listener answers
                // that with ECONNREFUSED (WSAECONNREFUSED 10061).
                val server = ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"))
                val ch = SteamAgentChannel(server)
                ch.listener = listener
                ch.persistent = persistent
                Thread({ ch.acceptLoop() }, "steam-agent-channel").apply { isDaemon = true }.start()
                Log.i(TAG, "listening on ${server.inetAddress.hostAddress}:${ch.port}")
                ch
            } catch (t: Throwable) {
                Log.w(TAG, "open failed", t)
                null
            }
        }
    }
}
