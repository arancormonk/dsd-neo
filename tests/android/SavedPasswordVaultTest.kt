// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.arancormonk.dsdneo

import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.LOADED
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.NONE
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.NOT_REMOVED
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.NOT_SAVED
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.RECORD_FILE
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.RECORD_LIMIT
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.SAVED
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.UNAVAILABLE
import io.github.arancormonk.dsdneo.SavedPasswordVault.Companion.UNREADABLE
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.security.InvalidKeyException
import java.security.ProviderException
import java.util.concurrent.Executor
import java.util.concurrent.RejectedExecutionException
import javax.crypto.Cipher
import javax.crypto.KeyGenerator
import javax.crypto.SecretKey
import javax.crypto.spec.IvParameterSpec

private const val PASSWORD = "correct horse \u00fc\u6f22"

/** A software key with a 12-byte IV and a 16-byte tag, as the Keystore's has, which fails [failures] times first. */
private class SoftSealer : SavedPasswordVault.Sealer {
    var key: SecretKey? = null
    var failures = 0
    var uses = 0
    var keysMade = 0
    var lies = false
    var duringSeal: () -> Unit = {}
    val handedOut = mutableListOf<ByteArray>()

    private fun use() {
        uses++
        if (failures > 0) {
            failures--
            throw ProviderException("busy")
        }
    }

    override fun seal(plain: ByteArray, bound: ByteArray): SavedPasswordVault.Sealer.Sealed {
        use()
        val made = key ?: KeyGenerator.getInstance("ChaCha20").run {
            init(256)
            generateKey()
        }.also {
            key = it
            keysMade++
        }
        val cipher = Cipher.getInstance("ChaCha20-Poly1305")
        cipher.init(Cipher.ENCRYPT_MODE, made)
        cipher.updateAAD(bound)
        val text = cipher.doFinal(plain)
        duringSeal()
        return SavedPasswordVault.Sealer.Sealed(cipher.iv, text)
    }

    override fun open(sealed: SavedPasswordVault.Sealer.Sealed, bound: ByteArray): ByteArray {
        use()
        val held = key ?: throw InvalidKeyException("no key")
        val cipher = Cipher.getInstance("ChaCha20-Poly1305")
        cipher.init(Cipher.DECRYPT_MODE, held, IvParameterSpec(sealed.iv))
        cipher.updateAAD(bound)
        val plain = cipher.doFinal(sealed.text)
        if (lies) {
            plain[0] = (plain[0] + 1).toByte()
        }
        handedOut += plain
        return plain
    }

    override fun deleteKey() {
        key = null
    }
}

/** Runs nothing until told to, as a worker busy with something else. */
private class HeldWorker : Executor {
    val waiting = ArrayDeque<Runnable>()
    var refuses = false

    override fun execute(work: Runnable) {
        if (refuses) {
            throw RejectedExecutionException()
        }
        waiting += work
    }

    fun run() {
        while (waiting.isNotEmpty()) {
            waiting.removeFirst().run()
        }
    }
}

private class FaultyDisk : SavedPasswordVault.Disk() {
    var failWrite = false
    var failMove = false
    var failEmpty = false
    var failDelete = false
    var failRead = false
    val written = mutableListOf<ByteArray>()

    override fun read(file: File, limit: Int) = if (failRead) throw IOException() else super.read(file, limit)

    override fun write(file: File, bytes: ByteArray) {
        written += bytes.copyOf()
        super.write(file, bytes)
        if (failWrite) throw IOException() // after the bytes landed, as a failed sync does
    }

    override fun move(from: File, to: File) = if (failMove) throw IOException() else super.move(from, to)
    override fun empty(file: File) = if (failEmpty) throw IOException() else super.empty(file)
    override fun delete(file: File) = if (failDelete) throw IOException() else super.delete(file)
}

private data class Answer(val request: Int, val outcome: Int, val password: String?)

private val folders = mutableListOf<File>()

private class Rig(val folder: File = Files.createTempDirectory("vault").toFile().also { folders += it }) {
    val sealer = SoftSealer()
    val worker = HeldWorker()
    val disk = FaultyDisk()
    val answers = mutableListOf<Answer>()
    val delivered = mutableListOf<ByteArray>()
    var waits = 0
    val record = File(folder, RECORD_FILE)
    val temporary = File(folder, "$RECORD_FILE.tmp")
    var vault = start()

    /** A new process over the same folder and key. */
    fun start() = SavedPasswordVault(folder, sealer, worker, { request, outcome, password ->
        answers += Answer(request, outcome, password?.toString(Charsets.UTF_8))
        password?.let { delivered += it }
    }, disk, { waits++ })

    fun save(request: Int, username: String = "alice", password: String = PASSWORD): ByteArray {
        val bytes = password.toByteArray(Charsets.UTF_8)
        vault.save(request, username, bytes)
        return bytes
    }

    fun answer(why: String): Answer {
        worker.run()
        check(answers.size == 1) { "$why: expected one answer, got $answers" }
        return answers.removeFirst()
    }

    fun silent(why: String) {
        worker.run()
        check(answers.isEmpty()) { "$why: got $answers" }
    }

    fun saved(username: String = "alice"): Rig {
        save(1, username)
        check(answer("a save") == Answer(1, SAVED, null)) { "a save is kept" }
        return this
    }

    fun load(request: Int = 9, username: String = "alice"): Answer {
        vault.load(request, username)
        return answer("a load")
    }

    fun noFiles(why: String) = check(folder.list()!!.isEmpty()) { "$why: ${folder.list()!!.toList()}" }

    fun wiped(why: String) = check((sealer.handedOut + delivered).all { bytes -> bytes.all { it == 0.toByte() } }) { why }
}

private fun ByteArray.holds(part: ByteArray) = part.isNotEmpty() && indices.any { at ->
    at + part.size <= size && part.indices.all { this[at + it] == part[it] }
}

private fun aSavedPasswordComesBackAfterARestart() {
    val rig = Rig()
    val handed = rig.save(1)
    check(handed.toString(Charsets.UTF_8) == PASSWORD) { "the array lives until the worker reaches it" }
    check(rig.answer("a save") == Answer(1, SAVED, null))
    check(handed.all { it == 0.toByte() }) { "the caller's array is overwritten" }
    rig.vault = rig.start()
    check(rig.vault.exists())
    check(rig.load() == Answer(9, LOADED, PASSWORD)) { "the same bytes come back" }
    rig.wiped("every opened copy is overwritten once delivered")
    check(rig.folder.list()!!.toList() == listOf(RECORD_FILE)) { "one file, no leftovers" }
    check(rig.disk.written.none { it.holds(PASSWORD.toByteArray()) || it.holds(PASSWORD.toByteArray(Charsets.UTF_16LE)) }) {
        "no write ever held the password"
    }
    val first = rig.record.readBytes()
    rig.saved()
    check(!first.contentEquals(rig.record.readBytes())) { "each save has an IV of its own" }
}

private fun nothingSavedIsNone() {
    val rig = Rig()
    check(!rig.vault.exists())
    check(rig.load() == Answer(9, NONE, null))
    check(rig.sealer.uses == 0 && rig.sealer.key == null) { "and no key is used or made for it" }
}

private fun anotherAccountsOrDamagedRecordIsRemoved() {
    val another = Rig().saved("alice")
    check(another.load(username = "bob") == Answer(9, UNREADABLE, null)) { "bound to its username" }
    another.noFiles("another account's record goes")
    check(another.waits == 0) { "a bad tag is final, not retried" }

    val damage = mapOf<String, (ByteArray) -> ByteArray>(
        "flipped" to { it.also { bytes -> bytes[bytes.size - 1] = (bytes[bytes.size - 1] + 1).toByte() } },
        "truncated" to { it.copyOf(20) },
        "empty" to { ByteArray(0) },
        "oversized" to { it.copyOf(RECORD_LIMIT + 1) },
        "unknown version" to { it.also { bytes -> bytes[0] = 2 } },
        "wrong IV length" to { it.also { bytes -> bytes[1] = 16 } },
    )
    for ((name, change) in damage) {
        val rig = Rig().saved()
        rig.record.writeBytes(change(rig.record.readBytes()))
        check(rig.load() == Answer(9, UNREADABLE, null)) { name }
        rig.noFiles(name)
    }
}

private fun aRecordThatWouldNotGoIsSaidToBeThere() {
    val rig = Rig().saved("alice")
    rig.disk.failEmpty = true
    rig.disk.failDelete = true
    check(rig.load(username = "bob") == Answer(9, NOT_REMOVED, null)) { "not reported as removed" }
    check(rig.vault.exists())
}

private fun aPassingFaultKeepsTheRecord() {
    val once = Rig().saved()
    once.sealer.failures = 1
    check(once.load() == Answer(9, LOADED, PASSWORD) && once.waits == 1) { "one retry" }

    val twice = Rig().saved()
    val used = twice.sealer.uses
    twice.sealer.failures = 2
    check(twice.load() == Answer(9, UNAVAILABLE, null) && twice.vault.exists()) { "then kept for the next start" }
    check(twice.sealer.uses == used + 2) { "and only one retry" }
    check(twice.load() == Answer(9, LOADED, PASSWORD))

    val noKey = Rig().saved()
    noKey.sealer.key = null
    check(noKey.load() == Answer(9, UNAVAILABLE, null) && noKey.vault.exists()) { "a missing key may be a passing fault" }
    check(noKey.sealer.key == null) { "a load never makes a key" }
    noKey.saved()
    check(noKey.load() == Answer(9, LOADED, PASSWORD)) { "the next save makes one" }

    val unread = Rig().saved()
    unread.disk.failRead = true
    check(unread.load() == Answer(9, UNAVAILABLE, null) && unread.record.length() > 0)
}

private fun aSaveThatCannotBeSealedKeepsNothing() {
    val replaced = Rig().saved()
    replaced.sealer.failures = 2
    replaced.save(2)
    check(replaced.answer("a key that fails twice") == Answer(2, SAVED, null) && replaced.sealer.keysMade == 2) {
        "is replaced once"
    }
    check(replaced.load() == Answer(9, LOADED, PASSWORD))

    // The new key cannot open what the old one sealed, so a failed write must not leave that behind as a record.
    val halfway = Rig().saved()
    halfway.sealer.failures = 2
    halfway.disk.failMove = true
    halfway.save(2)
    check(halfway.answer("a new key and a failed write") == Answer(2, NOT_SAVED, null))
    check(!halfway.vault.exists()) { "no record that nothing can open" }

    val kept = Rig().saved()
    kept.sealer.failures = 2
    kept.disk.failEmpty = true
    kept.disk.failDelete = true
    kept.save(2)
    check(kept.answer("an old record that would not go") == Answer(2, NOT_SAVED, null))
    check(kept.sealer.keysMade == 1) { "keeps its key" }

    val broken = Rig()
    broken.sealer.failures = 99
    val handed = broken.save(3)
    check(broken.answer("no working key") == Answer(3, NOT_SAVED, null))
    broken.noFiles("nothing is written")
    check(broken.disk.written.isEmpty() && handed.all { it == 0.toByte() })

    val lying = Rig()
    lying.sealer.lies = true
    lying.save(4)
    check(lying.answer("a key that does not read back") == Answer(4, NOT_SAVED, null))
    lying.noFiles("is never called saved")
    lying.wiped("its copies are overwritten")

    val refused = Rig()
    refused.worker.refuses = true
    val unqueued = refused.save(5)
    check(refused.answers == listOf(Answer(5, NOT_SAVED, null)) && unqueued.all { it == 0.toByte() }) {
        "a save the worker refuses is answered and overwritten"
    }
}

private fun aFailedWriteLeavesTheOldRecord() {
    for (failing in listOf<(FaultyDisk) -> Unit>({ it.failWrite = true }, { it.failMove = true })) {
        val rig = Rig().saved()
        failing(rig.disk)
        rig.save(2, password = "newer")
        check(rig.answer("a failed write") == Answer(2, NOT_SAVED, null))
        check(!rig.temporary.exists()) { "no temporary file is left" }
        check(rig.load() == Answer(9, LOADED, PASSWORD))
    }
}

private fun forgetIsImmediateAndFinal() {
    val rig = Rig().saved()
    check(rig.vault.forget())
    rig.noFiles("gone before the worker runs")
    rig.silent("forget answers nothing")
    check(rig.sealer.key == null) { "the key goes too" }

    val queued = Rig()
    val handed = queued.save(1)
    queued.vault.load(2, "alice")
    check(queued.vault.forget()) { "with nothing saved yet too" }
    queued.silent("work asked for before a forget does nothing")
    queued.noFiles("a queued save cannot bring it back")
    check(handed.all { it == 0.toByte() }) { "and its array is overwritten" }

    val sealing = Rig()
    sealing.sealer.duringSeal = { check(sealing.vault.forget()) }
    sealing.save(1)
    sealing.silent("a save caught while sealing")
    sealing.noFiles("writes nothing")
    check(sealing.disk.written.isEmpty())

    val opening = Rig().saved()
    opening.vault.load(2, "alice")
    check(opening.vault.forget())
    opening.saved("bob")
    check(opening.load(username = "bob") == Answer(9, LOADED, PASSWORD)) { "a save after a forget is kept" }
}

private fun forgetSaysWhenItCannot() {
    val undeleted = Rig().saved()
    undeleted.disk.failDelete = true
    check(undeleted.vault.forget()) { "emptied is forgotten" }
    check(undeleted.record.length() == 0L)
    undeleted.disk.failDelete = false
    undeleted.worker.run()
    check(undeleted.load() == Answer(9, UNREADABLE, null)) { "nothing comes back at the next start" }
    undeleted.noFiles("and the empty file goes")

    val unemptied = Rig().saved()
    unemptied.disk.failEmpty = true
    check(unemptied.vault.forget()) { "deleted is forgotten" }
    unemptied.noFiles("deleted")

    val stuck = Rig().saved()
    stuck.disk.failEmpty = true
    stuck.disk.failDelete = true
    check(!stuck.vault.forget()) { "neither: it says so" }
    stuck.worker.run()
    stuck.disk.failDelete = false
    check(stuck.vault.forget()) { "and a retry can finish it" }
    stuck.noFiles("after the retry")
}

private fun aLeftoverTemporaryFileGoes() {
    // The first save ever was cut short: there is no record beside it to make the app look.
    val first = Rig()
    first.temporary.writeBytes(byteArrayOf(1, 2, 3))
    check(!first.vault.exists()) { "no record" }
    first.noFiles("and the start's look removes it")
    first.temporary.writeBytes(byteArrayOf(1, 2, 3))
    first.disk.failDelete = true
    first.disk.failEmpty = true
    check(first.vault.exists()) { "one that will not go can still be forgotten" }

    val rig = Rig().saved()
    rig.temporary.writeBytes(byteArrayOf(1, 2, 3))
    check(rig.load() == Answer(9, LOADED, PASSWORD) && !rig.temporary.exists()) { "at the next load" }
    rig.temporary.writeBytes(byteArrayOf(1, 2, 3))
    check(rig.vault.forget())
    rig.noFiles("and at a forget")
}

fun main() {
    aSavedPasswordComesBackAfterARestart()
    nothingSavedIsNone()
    anotherAccountsOrDamagedRecordIsRemoved()
    aRecordThatWouldNotGoIsSaidToBeThere()
    aPassingFaultKeepsTheRecord()
    aSaveThatCannotBeSealedKeepsNothing()
    aFailedWriteLeavesTheOldRecord()
    forgetIsImmediateAndFinal()
    forgetSaysWhenItCannot()
    aLeftoverTemporaryFileGoes()
    folders.forEach { it.deleteRecursively() }
    println("SavedPasswordVaultTest: all passed")
}
