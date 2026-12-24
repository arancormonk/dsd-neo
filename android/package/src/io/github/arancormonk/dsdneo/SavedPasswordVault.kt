// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

import java.io.ByteArrayOutputStream
import java.io.File
import java.io.IOException
import java.nio.ByteBuffer
import java.nio.channels.FileChannel
import java.nio.file.Files
import java.nio.file.NoSuchFileException
import java.nio.file.StandardCopyOption
import java.nio.file.StandardOpenOption
import java.util.concurrent.Executor
import java.util.concurrent.RejectedExecutionException
import javax.crypto.BadPaddingException

/**
 * The saved RadioReference password (#1160): one encrypted record in a file, and the rules around it. Plain Kotlin, so
 * it runs on the JVM; [SavedPassword] gives it the Android Keystore, the no-backup folder and the way back to Qt.
 *
 * - The record is version, IV length, IV, ciphertext with its tag. The username is bound into the seal, so a record
 *   opens only for the account it was saved for. The password is never written in any other form: when it cannot be
 *   sealed it is not saved.
 * - [load] and [save] run in order on [worker]. [forget] acts at once on the caller's thread: under [lock], which a
 *   save holds for its whole file step, it raises [epoch], and a load or save submitted before it then does nothing.
 *   So a save still sealing cannot bring the record back, and no temporary file escapes a forget.
 * - Every password array handed to [save], and every one made here, is overwritten once used, on every path.
 */
class SavedPasswordVault(
    folder: File,
    private val sealer: Sealer,
    private val worker: Executor,
    private val deliver: (request: Int, outcome: Int, password: ByteArray?) -> Unit,
    private val disk: Disk = Disk(),
    private val waitBeforeRetry: () -> Unit = { Thread.sleep(RETRY_WAIT_MS) },
) {
    /** The key that seals the password. Any exception but [BadPaddingException] may be a passing fault of the store. */
    interface Sealer {
        class Sealed(val iv: ByteArray, val text: ByteArray)

        /** Makes the key when there is none. The IV is the cipher's own. */
        fun seal(plain: ByteArray, bound: ByteArray): Sealed

        /** Never makes a key. Throws [BadPaddingException] when the record is not this key's, or not bound to [bound]. */
        fun open(sealed: Sealed, bound: ByteArray): ByteArray

        fun deleteKey()
    }

    /** The file steps, apart so that a test can fail each one. */
    open class Disk {
        /** At most [limit] bytes; null when there is no such file. */
        @Throws(IOException::class)
        open fun read(file: File, limit: Int): ByteArray? = try {
            Files.newInputStream(file.toPath()).use { input ->
                val out = ByteArrayOutputStream()
                val chunk = ByteArray(1024)
                while (out.size() < limit) {
                    val n = input.read(chunk, 0, minOf(chunk.size, limit - out.size()))
                    if (n < 0) {
                        break
                    }
                    out.write(chunk, 0, n)
                }
                out.toByteArray()
            }
        } catch (_: NoSuchFileException) {
            null
        }

        @Throws(IOException::class)
        open fun write(file: File, bytes: ByteArray) {
            FileChannel.open(
                file.toPath(),
                StandardOpenOption.CREATE,
                StandardOpenOption.TRUNCATE_EXISTING,
                StandardOpenOption.WRITE,
            ).use { channel ->
                val left = ByteBuffer.wrap(bytes)
                while (left.hasRemaining()) {
                    channel.write(left)
                }
                channel.force(true)
            }
        }

        @Throws(IOException::class)
        open fun move(from: File, to: File) {
            Files.move(from.toPath(), to.toPath(), StandardCopyOption.REPLACE_EXISTING, StandardCopyOption.ATOMIC_MOVE)
        }

        /** Leaves nothing in [file], synced, so not even a failed delete or a power cut brings its bytes back. */
        @Throws(IOException::class)
        open fun empty(file: File) {
            try {
                FileChannel.open(file.toPath(), StandardOpenOption.WRITE, StandardOpenOption.TRUNCATE_EXISTING).use {
                    it.force(true)
                }
            } catch (_: NoSuchFileException) {
                // Nothing to empty.
            }
        }

        @Throws(IOException::class)
        open fun delete(file: File) {
            Files.deleteIfExists(file.toPath())
        }

        /** False only when the file is known to be absent. */
        open fun mayExist(file: File): Boolean = !Files.notExists(file.toPath())
    }

    private val record = File(folder, RECORD_FILE)
    private val temporary = File(folder, "$RECORD_FILE.tmp")
    private val lock = Any()
    private var epoch = 0L

    /**
     * Whether there is a record, or could be. Asked at every start, so it also removes the temporary file a process that
     * ended during a save left behind; one that will not go counts as a record, for [forget] to try again.
     */
    fun exists(): Boolean = synchronized(lock) {
        remove(temporary)
        disk.mayExist(record) || disk.mayExist(temporary)
    }

    /**
     * Answers [LOADED] with the password, or [NONE], [UNREADABLE] (and the record is gone), [NOT_REMOVED] (it should be,
     * and is not) or [UNAVAILABLE].
     */
    fun load(request: Int, username: String) {
        val submitted = synchronized(lock) { epoch }
        submit({ loadNow(request, username, submitted) }) { deliver(request, UNAVAILABLE, null) }
    }

    /** Answers [SAVED] or [NOT_SAVED]. Owns [password] from here on and overwrites it, whatever happens. */
    fun save(request: Int, username: String, password: ByteArray) {
        val submitted = synchronized(lock) { epoch }
        submit({
            try {
                saveNow(request, username, password, submitted)
            } finally {
                password.fill(0)
            }
        }) {
            password.fill(0)
            deliver(request, NOT_SAVED, null)
        }
    }

    /**
     * Removes the record at once and drops every load and save submitted before. The key goes too, on [worker], so what
     * storage may still hold of the record stays sealed.
     *
     * @return true when nothing readable is left for certain; false when neither emptying nor deleting it succeeded.
     */
    fun forget(): Boolean {
        val gone = synchronized(lock) {
            epoch++
            // Both, whatever the first one answers.
            val files = listOf(record, temporary).map(::remove)
            files.all { it }
        }
        submit({
            try {
                sealer.deleteKey()
            } catch (_: Exception) {
                // The record is what matters; the next save replaces a key that cannot be used.
            }
        }) {}
        return gone
    }

    private fun submit(work: () -> Unit, refused: () -> Unit) {
        try {
            worker.execute(work)
        } catch (_: RejectedExecutionException) {
            refused()
        }
    }

    private fun remove(file: File): Boolean {
        val emptied = succeeds { disk.empty(file) }
        val deleted = succeeds { disk.delete(file) }
        return emptied || deleted
    }

    private fun succeeds(step: () -> Unit): Boolean = try {
        step()
        true
    } catch (_: IOException) {
        false
    } catch (_: SecurityException) {
        false
    }

    private fun loadNow(request: Int, username: String, submitted: Long) {
        var failed = false
        val bytes = synchronized(lock) {
            if (epoch != submitted) {
                return
            }
            remove(temporary) // left by a process that ended during a save
            try {
                disk.read(record, RECORD_LIMIT + 1)
            } catch (_: IOException) {
                failed = true
                null
            }
        }
        if (failed) {
            deliver(request, UNAVAILABLE, null)
            return
        }
        if (bytes == null) {
            deliver(request, NONE, null)
            return
        }
        val sealed = parse(bytes)
        var password: ByteArray? = null
        var outcome = if (sealed == null) {
            UNREADABLE
        } else {
            try {
                password = retrying { sealer.open(sealed, bound(username)) }
                if (password.isEmpty()) UNREADABLE else LOADED
            } catch (_: BadPaddingException) {
                UNREADABLE
            } catch (_: Exception) {
                UNAVAILABLE
            }
        }
        try {
            val current = synchronized(lock) {
                if (epoch == submitted && outcome == UNREADABLE && !remove(record)) {
                    outcome = NOT_REMOVED
                }
                epoch == submitted
            }
            if (current) {
                deliver(request, outcome, if (outcome == LOADED) password else null)
            }
        } finally {
            password?.fill(0)
        }
    }

    private fun saveNow(request: Int, username: String, password: ByteArray, submitted: Long) {
        if (synchronized(lock) { epoch != submitted }) {
            return
        }
        val bytes = try {
            encode(sealAndCheck(password, bound(username), submitted))
        } catch (_: Exception) {
            null
        }
        val saved = synchronized(lock) {
            if (epoch != submitted) {
                return
            }
            bytes != null && bytes.size <= RECORD_LIMIT && publish(bytes)
        }
        deliver(request, if (saved) SAVED else NOT_SAVED, null)
    }

    private fun publish(bytes: ByteArray): Boolean {
        val done = succeeds {
            disk.write(temporary, bytes)
            disk.move(temporary, record)
        }
        if (!done) {
            remove(temporary)
        }
        return done
    }

    /**
     * Sealed, and opened again to the same bytes. A key that fails twice is replaced once: only a save makes keys. The
     * record that key sealed goes first, since nothing could open it afterwards; it is the one being replaced.
     */
    private fun sealAndCheck(password: ByteArray, bound: ByteArray, submitted: Long): Sealer.Sealed = try {
        try {
            sealOnce(password, bound)
        } catch (_: Exception) {
            waitBeforeRetry()
            sealOnce(password, bound)
        }
    } catch (_: Exception) {
        synchronized(lock) {
            check(epoch == submitted && remove(record)) { "forgotten meanwhile, or the old record would not go" }
        }
        sealer.deleteKey()
        sealOnce(password, bound)
    }

    private fun sealOnce(password: ByteArray, bound: ByteArray): Sealer.Sealed {
        val sealed = sealer.seal(password, bound)
        val opened = sealer.open(sealed, bound)
        val same = opened.contentEquals(password)
        opened.fill(0)
        check(same) { "the sealed record does not open to what was sealed" }
        return sealed
    }

    /** One more try after a short wait, except for a record that is simply not this key's or this account's. */
    private fun <T> retrying(step: () -> T): T = try {
        step()
    } catch (e: BadPaddingException) {
        throw e
    } catch (_: Exception) {
        waitBeforeRetry()
        step()
    }

    private fun bound(username: String) = (BOUND_PREFIX + username).toByteArray(Charsets.UTF_8)

    companion object {
        // What nativeSavedPassword() is told; DecoderHost::SavedPasswordOutcome has the same values.
        const val SAVED = 1
        const val NOT_SAVED = 2
        const val LOADED = 3
        const val NONE = 4
        const val UNREADABLE = 5
        const val UNAVAILABLE = 6
        const val NOT_REMOVED = 7

        const val RECORD_FILE = "rr_password.bin"
        const val RECORD_LIMIT = 4096
        private const val VERSION: Byte = 1
        private const val IV_BYTES = 12
        private const val TAG_BYTES = 16
        private const val BOUND_PREFIX = "dsd-neo:rr-password:1\u0000"
        private const val RETRY_WAIT_MS = 100L

        private fun encode(sealed: Sealer.Sealed): ByteArray {
            check(sealed.iv.size == IV_BYTES) { "unexpected IV length" }
            return byteArrayOf(VERSION, IV_BYTES.toByte()) + sealed.iv + sealed.text
        }

        private fun parse(bytes: ByteArray): Sealer.Sealed? {
            val head = 2 + IV_BYTES
            if (bytes.size > RECORD_LIMIT || bytes.size <= head + TAG_BYTES) {
                return null
            }
            if (bytes[0] != VERSION || bytes[1] != IV_BYTES.toByte()) {
                return null
            }
            return Sealer.Sealed(bytes.copyOfRange(2, head), bytes.copyOfRange(head, bytes.size))
        }
    }
}
