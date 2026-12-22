// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Copyright (C) 2026 by arancormonk <180709949+arancormonk@users.noreply.github.com>
 */

package io.github.arancormonk.dsdneo

import android.system.ErrnoException
import android.system.Os
import java.io.FileDescriptor
import java.io.FileInputStream
import java.io.FilterInputStream
import java.io.IOException
import java.io.InputStream

/**
 * The strict pair policy of an I/Q capture's Save (#940): its data file and its sidecar, both required, read as the
 * capture store selected them. RecordingExport writes them into one ZIP and asks this at every step.
 *
 * One baseline: [openBoth], at the start of the save, opens both files, never through a link at their names
 * ([RecordingDescriptor.open]), and takes each one's identity (device, inode, size, modification time) from the very
 * fstat() of the opened descriptor that was compared with the selection, the inspected device and inode included.
 * Every later check compares with exactly that baseline: right before each entry is read, its descriptor's fstat() and
 * its name's lstat() must equal it; no read may go past its size; after each entry is copied, the bytes read must be
 * its size, its descriptor's fstat() must equal it, and its name's lstat() must too; before the document is kept, and
 * before a Download-folder row is published, both names must. Anything else ([Broken]) fails the whole transfer.
 *
 * A file rewritten in place, keeping its size and modification time, and restored before its last check is not told
 * apart: no content is hashed.
 */
internal class CapturePair(private val paths: List<String>, private val selected: List<RecordingExport.Selected>) {
    /** [path] is gone ([gone]) or is not the file selected and read: the whole transfer is abandoned. */
    class Broken(val path: String, val gone: Boolean) :
        IOException(if (gone) "a capture file is gone: $path" else "a capture file changed: $path")

    /** A file as one stat saw it: what stays the same while it is the same file, unchanged. */
    private data class Identity(val device: Long, val inode: Long, val size: Long, val seconds: Long, val nanos: Long)

    /** One file opened at the start: its descriptor, its baseline, and the bytes read from it. */
    private class Opened(val fd: FileDescriptor, val identity: Identity) {
        @Volatile
        var read = 0L

        /** The stream [open] handed out owns [fd] and closes it; until then [close] does. */
        @Volatile
        var streamed = false
    }

    private val opened = arrayOfNulls<Opened>(paths.size)

    /** Whether [paths] and [names] are exactly a data file and its sidecar beside it, each entry named as its file. */
    fun named(names: List<String>): Boolean {
        if (paths.size != 2 || names.size != 2 || selected.size != 2) {
            return false
        }
        val data = java.io.File(paths[0])
        val sidecar = java.io.File(paths[1])
        return names[0] == data.name && names[1] == sidecar.name && sidecar.name == data.name + ".json" &&
            data.parent != null && data.parent == sidecar.parent
    }

    /**
     * Open both files before either is read, each the file selected: [Broken] when one is gone or is not, a file gone
     * first (both are looked at). The baseline is the checked fstat() of each, nothing read later.
     */
    fun openBoth() {
        var changed: Broken? = null
        for ((index, path) in paths.withIndex()) {
            val want = selected[index]
            when (val result = RecordingDescriptor.open(path, want.size, want.seconds, want.nanos)) {
                is RecordingDescriptor.Result.Opened -> {
                    opened[index] = Opened(result.fd, identityOf(result.stat))
                    // The file the capture store inspected, never one put in its place since with the same size and
                    // time: its device and inode too.
                    if (result.stat.st_dev != want.device || result.stat.st_ino != want.inode) {
                        changed = changed ?: Broken(path, gone = false)
                    }
                }
                RecordingDescriptor.Result.Gone -> throw Broken(path, gone = true)
                RecordingDescriptor.Result.Changed -> changed = changed ?: Broken(path, gone = false)
            }
        }
        changed?.let { throw it }
    }

    /**
     * [path]'s descriptor [openBoth] opened, to read once, checked against the baseline right before: its fstat() and
     * its name's lstat() (another file put there, or this one written to, since the start) — [Broken] otherwise.
     */
    fun open(path: String): InputStream {
        val entry = opened.getOrNull(paths.indexOf(path))
        check(entry != null && !entry.streamed) { "not a file of this pair, not opened, or read twice: $path" }
        val now = try {
            identityOf(Os.fstat(entry.fd))
        } catch (e: ErrnoException) {
            throw Broken(path, gone = false)
        }
        if (now != entry.identity) {
            throw Broken(path, gone = false)
        }
        checkName(path, entry)
        entry.streamed = true
        return RecordingExport.pairStream(path, PairInputStream(path, entry))
    }

    /**
     * [path]'s entry is written, its stream not closed yet: every byte of the file selected was read, its descriptor
     * still says what the baseline says, and its name still leads to it.
     */
    fun entryDone(path: String) {
        val entry = opened.getOrNull(paths.indexOf(path)) ?: throw Broken(path, gone = false)
        val now = try {
            identityOf(Os.fstat(entry.fd))
        } catch (e: ErrnoException) {
            throw Broken(path, gone = false)
        }
        if (entry.read != entry.identity.size || now != entry.identity) {
            throw Broken(path, gone = false)
        }
        checkName(path, entry)
    }

    /** Both names still lead to the baseline's files, unchanged: [Broken] otherwise, a file gone first. */
    fun verifyBoth() {
        var changed: Broken? = null
        for ((index, path) in paths.withIndex()) {
            try {
                checkName(path, opened[index] ?: throw Broken(path, gone = false))
            } catch (e: Broken) {
                if (e.gone) throw e
                changed = changed ?: e
            }
        }
        changed?.let { throw it }
    }

    /** What a [stands] that failed found: a file gone wins over one changed. Null while every check stood. */
    @Volatile
    var broken: Broken? = null
        private set

    /** [verifyBoth] as a yes or no, for a check that cannot throw; what failed is kept in [broken]. */
    fun stands(): Boolean = try {
        verifyBoth()
        true
    } catch (e: Broken) {
        if (broken?.gone != true) broken = e
        false
    }

    /** Close every descriptor no stream took over. */
    fun close() {
        for (entry in opened) {
            if (entry != null && !entry.streamed) {
                entry.streamed = true
                RecordingDescriptor.close(entry.fd)
            }
        }
    }

    private fun checkName(path: String, entry: Opened) {
        val now = try {
            Os.lstat(path)
        } catch (e: ErrnoException) {
            throw Broken(path, gone = e.errno == android.system.OsConstants.ENOENT)
        }
        if (!android.system.OsConstants.S_ISREG(now.st_mode) || identityOf(now) != entry.identity) {
            throw Broken(path, gone = false)
        }
    }

    private fun identityOf(stat: android.system.StructStat) =
        Identity(stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtim.tv_sec, stat.st_mtim.tv_nsec)

    /** Reads [entry]'s descriptor, counting what it gives, and closes it with the stream. */
    private class PairInputStream(private val path: String, private val entry: Opened) :
        FilterInputStream(FileInputStream(entry.fd)) {
        override fun read(): Int {
            val b = super.read()
            if (b >= 0) counted(1)
            return b
        }

        override fun read(b: ByteArray, off: Int, len: Int): Int {
            val n = super.read(b, off, len)
            if (n > 0) counted(n)
            return n
        }

        private fun counted(n: Int) {
            entry.read += n
            // Past its selected size the file is not the one selected: stop before this chunk reaches the ZIP.
            if (entry.read > entry.identity.size) {
                throw Broken(path, gone = false)
            }
            RecordingExport.pairRead(path, entry.read)
        }

        override fun close() {
            try {
                super.close()
            } finally {
                RecordingDescriptor.close(entry.fd)
            }
        }
    }
}
