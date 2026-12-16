package com.K1rAQu.Machlator

/**
 * How a game of a store's list stands on this phone, and whether the list shows it. One rule for Steam, GOG and Epic;
 * no Android classes: the PC test is tests/test_library/StoreLogicTest.kt.
 *
 * Why it exists (user, 2026-12-15): the stores used to list only a game whose executable had been read and had arm64
 * code. Everything else vanished without a word - Intel-only games (Tomb Raider on Steam), but also games whose check
 * had failed (a server answered 503 while Info.plist was fetched, and "no executable" was kept for good), and the
 * players took it for a game the launcher cannot see. Now a game is left out of the short list only when it is KNOWN
 * not to run here; one that could not be checked is listed with that said; and the long list shows every Mac game of
 * the account with what is wrong with it. Installing any of them reads its files again.
 */
object StoreListing {
    // What a look at a game's files found, as kept on disk. 1 and 2 are SteamSession.MAC_INTEL and MAC_ARM.
    const val INTEL_ONLY = 1
    const val ARM64 = 2
    /** Nothing that could be judged; the kept reason says what was in the way. */
    const val NOTHING = 3
    /** The store has no Mac build of the game at all. */
    const val NO_MAC = 4

    /**
     * The rules a kept result was made with. A result of an older rule still serves, but the game is looked at again.
     * 2 (0.3.98): launch scripts and 32-bit programs are read, all of a game's bundles are considered, a failed
     * request is not a result, and the libraries of online services are noted.
     */
    const val RULE = 2

    enum class State {
        /** An arm64 program was found in its files. */
        ARM,
        /** Not looked at yet; the publisher says it is for Apple silicon. */
        DECLARED,
        /** The publisher says Apple silicon, the program in the files is Intel only. */
        CONFLICT,
        /** The check was tried and failed (the network, the store's servers): not known. */
        UNREAD,
        /** The files were read, but what the game starts with is not a program this launcher can judge. */
        UNCLEAR,
        /** Intel only: on a Mac it would need Rosetta. */
        INTEL,
        /** A Windows game in a wrapper (Wine, Cider, eON). */
        WRAPPER,
        /** The account has no licence for the Mac files. */
        NOT_OWNED,
        /** Files whose names differ only in the case of letters: cannot be laid out on the phone's storage. */
        CASE_CLASH,
        /** The store says "Mac", but gives no Mac files. */
        NO_FILES,
        /** There are files for the Mac, but no .app among them. */
        NO_APP,
        /** The check is still to come. */
        CHECKING,
    }

    /** The reason kept for a game with no .app among its files (StoreDownload.look). */
    const val REASON_NO_APP = "no .app among the files"

    /**
     * [result]: what a look found, null when there was none; [wrapper] and [reason] as kept with it; [declaredArm]: the
     * publisher marked the game for Apple silicon; [failed]: the look was tried in this run of the app and failed.
     */
    fun state(result: Int?, wrapper: String, reason: String, declaredArm: Boolean, failed: Boolean): State = when {
        result == null -> if (declaredArm) State.DECLARED else if (failed) State.UNREAD else State.CHECKING
        wrapper.isNotEmpty() -> State.WRAPPER
        result == ARM64 -> State.ARM
        result == INTEL_ONLY -> if (declaredArm) State.CONFLICT else State.INTEL
        result == NO_MAC -> State.NO_FILES
        "not owned" in reason -> State.NOT_OWNED
        "differ only in case" in reason -> State.CASE_CLASH
        "no macOS depot" in reason || "no files to download" in reason -> State.NO_FILES
        REASON_NO_APP in reason -> State.NO_APP
        else -> State.UNCLEAR
    }

    /** Whether the list shows the game: the long one ([all]) every Mac game, the short one all but those known not to run. */
    fun shown(state: State, all: Boolean, declaredArm: Boolean): Boolean = when (state) {
        State.ARM, State.DECLARED, State.CONFLICT, State.UNREAD, State.UNCLEAR -> true
        // A game sold as one for Apple silicon is not left out without a word (2026-12-11, Cyberpunk 2077).
        State.NOT_OWNED, State.CASE_CLASH, State.NO_FILES, State.NO_APP -> all || declaredArm
        State.INTEL, State.WRAPPER, State.CHECKING -> all
    }

    /** Whether nothing speaks against the game: such games come first in the long list. */
    fun runs(state: State): Boolean = state == State.ARM || state == State.DECLARED

    /** Known not to run here: shown greyed. */
    fun hopeless(state: State): Boolean = when (state) {
        State.INTEL, State.WRAPPER, State.NOT_OWNED, State.CASE_CLASH, State.NO_FILES, State.NO_APP -> true
        else -> false
    }

    /**
     * Whether a game is looked at (again). [again]: the player asked for the list to be read anew, so whatever is not
     * settled is tried once more; a processor that was really read of the same build stays.
     */
    fun toCheck(result: Int?, rule: Int, again: Boolean): Boolean = result == null || rule < RULE || (again && result == NOTHING)

    const val EOS = "EOS"
    const val EAC = "EAC"
    const val BATTLEYE = "BattlEye"

    /** Libraries of online services a game carries that may stand in the way of its online play: "EOS,EAC" or "". */
    fun notes(paths: Iterable<String>): String {
        val out = LinkedHashSet<String>()
        for (p in paths) {
            val l = p.lowercase()
            if ("eossdk" in l) out += EOS
            if ("easyanticheat" in l) out += EAC
            if ("battleye" in l || l.endsWith("/beclient.dylib")) out += BATTLEYE
        }
        return out.sorted().joinToString(",")
    }

    private const val PLIST = "/contents/info.plist"
    /** Bundles beside the game that are not the game. */
    private val TOOLS = listOf("crash", "report", "updat", "helper", "install", "setup", "diagnos", "bootstrap", "launcher",
        "editor", "server", "config", "settings")

    /**
     * The .app bundles to look into, the likeliest first: those the store's own launcher starts ([launch]), else the one
     * nearest to the game's folder; then the other bundles of the folder that do not look like a tool. A bundle inside
     * another one counts only when there is no other.
     */
    fun bundles(paths: Iterable<String>, launch: List<String>): List<String> {
        val all = paths.filter { it.length > PLIST.length && it.lowercase().endsWith(".app$PLIST") }.map { it.dropLast(PLIST.length) }.distinct()
        val top = all.filter { a -> a.split('/').dropLast(1).none { it.endsWith(".app", ignoreCase = true) } }.ifEmpty { all }.sortedBy { it.length }
        val first = launch.mapNotNull { l -> all.firstOrNull { it.equals(l, ignoreCase = true) } }.distinct().ifEmpty { top.take(1) }
        return first + top.filter { a -> a !in first && TOOLS.none { it in a.substringAfterLast('/').lowercase() } }
    }
}