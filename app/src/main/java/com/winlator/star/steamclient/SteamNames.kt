package com.winlator.star.steamclient

import android.net.LocalServerSocket
import android.net.LocalSocket
import android.net.LocalSocketAddress
import android.util.Log
import java.io.DataInputStream
import java.io.File
import java.net.InetAddress
import java.net.UnknownHostException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.Executors

/**
 * Host names for Steam when it runs without proot ([SteamNoProot]): the preloaded library asks here,
 * in glibc's name-service format, and Android's own resolver answers.
 */
internal class SteamNames private constructor(private val bound: LocalSocket, private val server: LocalServerSocket) {
    private val workers = Executors.newFixedThreadPool(4) { Thread(it, "blsteam-names").apply { isDaemon = true } }
    @Volatile private var closed = false

    private fun accept() {
        while (!closed) {
            val client = try { server.accept() } catch (e: Exception) { if (closed) return; Thread.sleep(50); continue }
            try { workers.execute { client.use { try { serve(it) } catch (_: Exception) { } } } } catch (_: Exception) { client.close() }
        }
    }

    private fun serve(client: LocalSocket) {
        client.soTimeout = 1500
        val input = DataInputStream(client.inputStream)
        val head = ByteArray(12).also(input::readFully)
        val ints = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN)
        val version = ints.int; val type = ints.int; val size = ints.int
        if (version != 2 || type != GETAI || size !in 2..1024) return
        val name = String(ByteArray(size).also(input::readFully), 0, size - 1, Charsets.ISO_8859_1)
        val found = try { InetAddress.getAllByName(name).map { it.address }.take(32) } catch (e: UnknownHostException) { emptyList() }
        val bytes = found.sumOf { it.size }
        val reply = ByteBuffer.allocate(24 + bytes + found.size).order(ByteOrder.LITTLE_ENDIAN)
        reply.putInt(2).putInt(if (found.isEmpty()) 0 else 1).putInt(found.size).putInt(bytes).putInt(0).putInt(if (found.isEmpty()) TRY_AGAIN else 0)
        found.forEach { reply.put(it) }
        found.forEach { reply.put(if (it.size == 4) 2.toByte() else 10.toByte()) }
        client.outputStream.write(reply.array())
    }

    private fun close() {
        closed = true
        try { android.system.Os.shutdown(bound.fileDescriptor, android.system.OsConstants.SHUT_RDWR) } catch (_: Exception) { }
        try { server.close() } catch (_: Exception) { }
        try { bound.close() } catch (_: Exception) { }
        workers.shutdownNow()
    }

    companion object {
        private const val GETAI = 14
        private const val TRY_AGAIN = 2
        private var current: SteamNames? = null

        /** Starts answering for the base at [root], in place of an earlier start. */
        @Synchronized fun start(root: File) {
            stop()
            val path = File(root, "run/nscd/socket")
            path.parentFile?.mkdirs()
            path.delete()
            val socket = LocalSocket(LocalSocket.SOCKET_STREAM)
            socket.bind(LocalSocketAddress(path.path, LocalSocketAddress.Namespace.FILESYSTEM))
            val names = SteamNames(socket, LocalServerSocket(socket.fileDescriptor))
            Thread(names::accept, "blsteam-names-accept").apply { isDaemon = true }.start()
            current = names
            Log.i("BLSteam", "answering host names at $path")
        }

        @Synchronized fun stop() { current?.close(); current = null }
    }
}
