package com.K1rAQu.Machlator

import java.io.File

/**
 * A bundle's launch shell script (launcher.sh, Launch.sh, run.sh ...) read as data: which executable it starts, with
 * which arguments, in which folder and with which environment variables. The script is never run: there is no shell
 * here, and a game's script is not ours to execute. Some .NET / FNA / MonoGame games name such a script as their
 * CFBundleExecutable (ScourgeBringer, 2026-12-08: "Launch.sh" sets DYLD_LIBRARY_PATH, cd's to its own folder and
 * starts ./ScourgeBringer "$@").
 *
 * What is understood, the common shapes of these bootstraps:
 *  - comments, a shebang, blank lines, `set -e` and similar no-op builtins;
 *  - `cd DIR`, `cd "$(dirname "$0")"`, `` cd "`dirname "$0"`" ``, `cd "$(cd "$(dirname "$0")" && pwd)"`;
 *  - `NAME=value`, `export NAME=value`, `export NAME`, `${NAME}`, `${NAME:-default}`, `$NAME`, `$0`, `$@`, `$*`;
 *  - command substitution of `dirname`, `basename`, `pwd`, `uname` (Darwin), `uname -m` (arm64), `cd X && pwd`;
 *  - `if [ a == b ]; then ... elif ...; else ... fi` with `=`, `==`, `!=`, `-z`, `-n`, `-d`, `-f`, `-e` tests,
 *    `&&` / `||` between tests and `!`; a test it cannot decide counts as false (and is noted);
 *  - the command that starts the game: `exec X ...`, or the last line that runs a file (`./X`, `"$DIR/X"`, `/abs/X`).
 *    "$@" / $@ / "$*" stand for the launcher's own arguments: none.
 * Anything else is noted in [Parsed.notes] and skipped.
 */
object LaunchScript {
    /** Script names looked for when Info.plist names no Mach-O executable (case-insensitive). */
    val NAMES = listOf("launcher.sh", "launch.sh", "run.sh", "start.sh")

    class Parsed(
        /** The executable the script starts, an absolute path with "/"; null when none was found. */
        val executable: String?,
        val args: List<String>,
        /** The folder the script works in when it starts the game (its `cd`), an absolute path with "/". */
        val workDir: String,
        /** Variables the script exports (or sets before the start line), in order. */
        val env: LinkedHashMap<String, String>,
        val notes: List<String>,
    )

    private val NOOP = setOf("set", "chmod", "echo", "printf", "true", ":", "umask", "ulimit", "trap", "unset", "shift",
        "wait", "mkdir", "touch", "rm", "ln", "cp", "mv", "sleep", "shopt", "local", "readonly", "declare", "typeset",
        "return", "exit", "test", "[", "source", ".", "alias", "hash", "type", "command", "which", "printenv", "env_check")

    /** True for a file that starts with "#!" (a script, not a Mach-O executable). */
    fun isScript(f: File): Boolean = runCatching {
        f.inputStream().use { val b = ByteArray(2); it.read(b) == 2 && b[0] == '#'.code.toByte() && b[1] == '!'.code.toByte() }
    }.getOrDefault(false)

    fun parse(script: File): Parsed = parse(script.readText(), script.absolutePath.replace('\\', '/'))

    /** [script] is where the script lives ($0); relative paths start from its folder. */
    fun parse(text: String, scriptPath: String): Parsed {
        val st = State(scriptPath)
        val lines = joinContinuations(text)
        val stack = ArrayList<Cond>()
        var exec: Pair<String, List<String>>? = null
        var execEnv: LinkedHashMap<String, String>? = null
        var execDir: String? = null
        for (raw in lines) {
            for (stmt in splitStatements(raw)) {
                val line = stmt.trim()
                if (line.isEmpty() || line.startsWith("#")) continue
                val head = line.substringBefore(' ').substringBefore('\t')
                when (head) {
                    "if", "elif" -> {
                        val cond = line.removePrefix(head).trim().removeSuffix("then").trim().removeSuffix(";").trim()
                        if (head == "if") {
                            val parentActive = stack.all { it.active }
                            val v = parentActive && st.test(cond)
                            stack += Cond(active = v, taken = v, parentActive = parentActive)
                        } else {
                            val c = stack.lastOrNull() ?: continue
                            val v = c.parentActive && !c.taken && st.test(cond)
                            c.active = v
                            if (v) c.taken = true
                        }
                        continue
                    }
                    "else" -> { stack.lastOrNull()?.let { it.active = it.parentActive && !it.taken; it.taken = true }; continue }
                    "fi" -> { if (stack.isNotEmpty()) stack.removeAt(stack.size - 1); continue }
                    "then", "do", "done", "esac", "{", "}" -> continue
                }
                if (!stack.all { it.active }) continue
                val words = st.words(line)
                if (words.isEmpty()) continue
                // Assignments before a command (NAME=v cmd) or alone.
                var i = 0
                val local = LinkedHashMap<String, String>()
                while (i < words.size && ASSIGN.matches(words[i].raw)) {
                    val name = words[i].raw.substringBefore('=')
                    local[name] = words[i].value.substringAfter('=')
                    i++
                }
                if (i == words.size) {
                    for ((k, v) in local) st.set(k, v, export = st.exported.contains(k))
                    continue
                }
                val cmd = words[i].value
                val rest = words.drop(i + 1)
                when (cmd) {
                    "export" -> for (w in rest) {
                        if (ASSIGN.matches(w.raw)) st.set(w.raw.substringBefore('='), w.value.substringAfter('='), export = true)
                        else st.exportName(w.value)
                    }
                    "cd" -> st.cd(rest.firstOrNull()?.value ?: "")
                    "exec" -> {
                        val target = rest.firstOrNull() ?: continue
                        exec = st.resolve(target.value) to argsOf(rest.drop(1))
                        execEnv = LinkedHashMap(st.env()).apply { putAll(local) }
                        execDir = st.cwd
                    }
                    in NOOP -> {}
                    else -> {
                        if (looksLikeProgram(words[i])) {
                            exec = st.resolve(cmd) to argsOf(rest)
                            execEnv = LinkedHashMap(st.env()).apply { putAll(local) }
                            execDir = st.cwd
                        } else {
                            st.notes += "skipped: $line"
                        }
                    }
                }
            }
        }
        return Parsed(exec?.first, exec?.second ?: emptyList(), execDir ?: st.cwd, execEnv ?: st.env(), st.notes)
    }

    private class Cond(var active: Boolean, var taken: Boolean, val parentActive: Boolean)

    private val ASSIGN = Regex("^[A-Za-z_][A-Za-z0-9_]*=.*", RegexOption.DOT_MATCHES_ALL)

    /** A word that names a file to run: a path (./x, /x, dir/x) or something a variable expanded into a path. */
    private fun looksLikeProgram(w: Word): Boolean = w.value.contains('/') || w.raw.startsWith("$") || w.raw.startsWith("\"$")

    /** The arguments: "$@" / $@ / "$*" (the launcher's own, none) drop out; empty unquoted expansions too. */
    private fun argsOf(ws: List<Word>): List<String> = ws.filter { !it.isAllArgs && !(it.value.isEmpty() && !it.quoted) }.map { it.value }

    private fun joinContinuations(text: String): List<String> {
        val out = ArrayList<String>()
        val sb = StringBuilder()
        for (l in text.replace("\r\n", "\n").split('\n')) {
            if (l.endsWith("\\")) { sb.append(l.dropLast(1)).append(' '); continue }
            sb.append(l)
            out += sb.toString()
            sb.setLength(0)
        }
        if (sb.isNotEmpty()) out += sb.toString()
        return out
    }

    /** Splits on `;` outside quotes and substitutions (`then` after `;` becomes its own statement). */
    private fun splitStatements(line: String): List<String> {
        val out = ArrayList<String>()
        val sb = StringBuilder()
        var q = 0.toChar()
        var depth = 0
        var i = 0
        while (i < line.length) {
            val c = line[i]
            when {
                q != 0.toChar() -> { if (c == q) q = 0.toChar() else if (c == '\\' && q == '"' && i + 1 < line.length) { sb.append(c); i++; sb.append(line[i]); i++; continue }; sb.append(c) }
                c == '\'' || c == '"' || c == '`' -> { q = c; sb.append(c) }
                c == '#' && (sb.isEmpty() || sb.last().isWhitespace()) && depth == 0 -> break
                c == '$' && i + 1 < line.length && line[i + 1] == '(' -> { depth++; sb.append("$("); i += 2; continue }
                c == ')' && depth > 0 -> { depth--; sb.append(c) }
                c == ';' && depth == 0 -> { out += sb.toString(); sb.setLength(0) }
                else -> sb.append(c)
            }
            i++
        }
        out += sb.toString()
        return out.map { it.trim() }.filter { it.isNotEmpty() }
    }

    private class Word(val raw: String, val value: String, val quoted: Boolean, val isAllArgs: Boolean)

    private fun dirname(p: String): String {
        val s = p.trimEnd('/')
        val i = s.lastIndexOf('/')
        return when { i < 0 -> "."; i == 0 -> "/"; else -> s.substring(0, i) }
    }

    private class State(val script: String) {
        var cwd: String = dirname(script)
        val vars = LinkedHashMap<String, String>()
        val exported = LinkedHashSet<String>()
        val notes = ArrayList<String>()

        fun env(): LinkedHashMap<String, String> = LinkedHashMap<String, String>().apply { for (k in exported) put(k, vars[k] ?: "") }
        fun set(k: String, v: String, export: Boolean) { vars[k] = v; if (export) exported += k }
        fun exportName(k: String) { exported += k; vars.putIfAbsent(k, "") }

        fun resolve(p: String): String = normalize(if (p.startsWith("/")) p else "$cwd/$p")

        fun cd(p: String) {
            if (p.isEmpty() || p == "~") { notes += "cd to HOME ignored"; return }
            cwd = resolve(p)
        }

        fun normalize(path: String): String {
            val parts = ArrayList<String>()
            for (s in path.split('/')) {
                when (s) {
                    "", "." -> {}
                    ".." -> if (parts.isNotEmpty()) parts.removeAt(parts.size - 1)
                    else -> parts += s
                }
            }
            return "/" + parts.joinToString("/")
        }

        /** The value of a command substitution; "" (and a note) for a command not understood. */
        fun substitute(cmd: String): String {
            val ws = words(cmd)
            if (ws.isEmpty()) return ""
            // cd X && pwd
            val and = cmd.indexOf("&&")
            if (and >= 0) {
                val saved = cwd
                val first = words(cmd.substring(0, and))
                if (first.firstOrNull()?.value == "cd") cd(first.getOrNull(1)?.value ?: "")
                val r = substitute(cmd.substring(and + 2).trim())
                cwd = saved
                return r
            }
            return when (ws[0].value) {
                "dirname" -> ws.getOrNull(1)?.value?.let { dirname(it) } ?: "."
                "basename" -> ws.getOrNull(1)?.value?.trimEnd('/')?.substringAfterLast('/') ?: ""
                "pwd" -> cwd
                "uname" -> if (ws.getOrNull(1)?.value == "-m" || ws.getOrNull(1)?.value == "-p") "arm64" else "Darwin"
                "echo" -> ws.drop(1).joinToString(" ") { it.value }
                "realpath", "readlink" -> ws.lastOrNull()?.value?.let { resolve(it) } ?: ""
                else -> { notes += "command substitution not understood: $cmd"; "" }
            }
        }

        fun variable(name: String): String = when (name) {
            "0" -> script
            "HOME" -> vars["HOME"] ?: ""
            "PWD" -> cwd
            else -> vars[name] ?: ""
        }

        /** Shell words with quotes removed and expansions done (no globbing, no field splitting of expansions). */
        fun words(line: String): List<Word> {
            val out = ArrayList<Word>()
            var i = 0
            while (i < line.length) {
                while (i < line.length && line[i].isWhitespace()) i++
                if (i >= line.length) break
                val start = i
                val sb = StringBuilder()
                var quoted = false
                var allArgs = false
                while (i < line.length && !line[i].isWhitespace()) {
                    val c = line[i]
                    when (c) {
                        '\'' -> { quoted = true; val e = line.indexOf('\'', i + 1).let { if (it < 0) line.length else it }; sb.append(line, i + 1, e); i = e + 1 }
                        '"' -> {
                            quoted = true
                            i++
                            while (i < line.length && line[i] != '"') {
                                when {
                                    line[i] == '\\' && i + 1 < line.length -> { sb.append(line[i + 1]); i += 2 }
                                    line[i] == '$' -> { val (v, n, all) = expand(line, i); sb.append(v); allArgs = allArgs || all; i = n }
                                    line[i] == '`' -> { val e = line.indexOf('`', i + 1).let { if (it < 0) line.length else it }; sb.append(substitute(line.substring(i + 1, e))); i = e + 1 }
                                    else -> { sb.append(line[i]); i++ }
                                }
                            }
                            i++
                        }
                        '`' -> { val e = line.indexOf('`', i + 1).let { if (it < 0) line.length else it }; sb.append(substitute(line.substring(i + 1, e))); i = e + 1 }
                        '\\' -> { if (i + 1 < line.length) sb.append(line[i + 1]); i += 2 }
                        '$' -> { val (v, n, all) = expand(line, i); sb.append(v); allArgs = allArgs || all; i = n }
                        else -> { sb.append(c); i++ }
                    }
                }
                out += Word(line.substring(start, minOf(i, line.length)), sb.toString(), quoted, allArgs && sb.isEmpty())
            }
            return out
        }

        /** Expands the `$...` at [i]: value, index after it, whether it was $@ / $*. */
        private fun expand(line: String, i: Int): Triple<String, Int, Boolean> {
            if (i + 1 >= line.length) return Triple("$", i + 1, false)
            val c = line[i + 1]
            return when {
                c == '@' || c == '*' -> Triple("", i + 2, true)
                c == '#' -> Triple("0", i + 2, false)
                c == '(' -> {
                    var depth = 1
                    var j = i + 2
                    var q = 0.toChar()
                    while (j < line.length && depth > 0) {
                        val d = line[j]
                        if (q != 0.toChar()) { if (d == q) q = 0.toChar() }
                        else if (d == '"' || d == '\'') q = d
                        else if (d == '(') depth++
                        else if (d == ')') depth--
                        j++
                    }
                    Triple(substitute(line.substring(i + 2, j - 1)), j, false)
                }
                c == '{' -> {
                    val e = line.indexOf('}', i + 2).let { if (it < 0) line.length else it }
                    val body = line.substring(i + 2, e)
                    val name = body.takeWhile { it.isLetterOrDigit() || it == '_' }
                    val op = body.substring(name.length)
                    val v = variable(name)
                    val r = when {
                        name == "@" || body == "@" || body == "*" -> return Triple("", e + 1, true)
                        op.startsWith(":-") -> v.ifEmpty { op.substring(2) }
                        op.startsWith("-") -> if (vars.containsKey(name)) v else op.substring(1)
                        op.startsWith(":+") -> if (v.isNotEmpty()) op.substring(2) else ""
                        else -> v
                    }
                    Triple(r, e + 1, false)
                }
                c.isDigit() -> Triple(if (c == '0') script else "", i + 2, false)
                c.isLetter() || c == '_' -> {
                    var j = i + 1
                    while (j < line.length && (line[j].isLetterOrDigit() || line[j] == '_')) j++
                    Triple(variable(line.substring(i + 1, j)), j, false)
                }
                else -> Triple("$", i + 1, false)
            }
        }

        /** `[ ... ]` / `[[ ... ]]` tests joined by && / ||, with `!`; undecidable = false. */
        fun test(cond: String): Boolean {
            val orParts = splitTop(cond, "||")
            if (orParts.size > 1) return orParts.any { test(it) }
            val andParts = splitTop(cond, "&&")
            if (andParts.size > 1) return andParts.all { test(it) }
            var c = cond.trim()
            var neg = false
            if (c.startsWith("! ")) { neg = true; c = c.substring(2).trim() }
            c = c.removePrefix("[[").removeSuffix("]]").removePrefix("[").removeSuffix("]").trim()
            if (c.startsWith("! ")) { neg = !neg; c = c.substring(2).trim() }
            val w = words(c).map { it.value }
            val r: Boolean? = when {
                w.size == 2 && w[0] == "-z" -> w[1].isEmpty()
                w.size == 2 && w[0] == "-n" -> w[1].isNotEmpty()
                w.size == 2 && w[0] == "-d" -> File(resolve(w[1])).isDirectory
                w.size == 2 && (w[0] == "-f" || w[0] == "-e" || w[0] == "-x") -> File(resolve(w[1])).exists()
                w.size == 3 && (w[1] == "=" || w[1] == "==") -> w[0] == w[2]
                w.size == 3 && w[1] == "!=" -> w[0] != w[2]
                w.size == 1 && words(c).firstOrNull()?.quoted == true -> w[0].isNotEmpty()
                else -> null
            }
            if (r == null) { notes += "condition not understood (taken as false): $cond"; return false }
            return r != neg
        }

        private fun splitTop(s: String, sep: String): List<String> {
            val out = ArrayList<String>()
            var depth = 0
            var q = 0.toChar()
            var last = 0
            var i = 0
            while (i < s.length) {
                val c = s[i]
                if (q != 0.toChar()) { if (c == q) q = 0.toChar() }
                else if (c == '"' || c == '\'') q = c
                else if (c == '[' || c == '(') depth++
                else if (c == ']' || c == ')') depth--
                else if (depth == 0 && s.startsWith(sep, i)) { out += s.substring(last, i); i += sep.length; last = i; continue }
                i++
            }
            out += s.substring(last)
            return out.map { it.trim() }.filter { it.isNotEmpty() }
        }
    }
}
