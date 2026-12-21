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
 * Each file is opened once, never through a link at its name ([RecordingDescriptor.open]), and must be the file
 * selected (size and modification time); its device and inode are taken from the descriptor then. After its entry is
 * copied, the bytes read must be its size, its descriptor must still say so, and its name must still lead to that file.
 * Before the document is kept, and before a Download-folder row is published, both names must still lead to the files
 * read, unchanged. Anything else ([Broken]) fails the whole transfer.
 */
internal class CapturePair(private val paths: List<String>, private val selected: List<RecordingExport.Selected>) {
    /** [path] is gone ([gone]) or is not the file selected and read: the whole transfer is abandoned. */
    class Broken(val path: String, val gone: Boolean) :
        IOException(if (gone) "a capture file is gone: $path" else "a capture file changed: $path")

    /** A file as one stat saw it: what stays the same while it is the same file, unchanged. */
    private data class Identity(val device: Long, val inode: Long, val size: Long, val seconds: Long, val nanos: Long)

    /** One file opened: its descriptor, as it was at the open, and the bytes read from it. */
    private class Opened(val fd: FileDescriptor, val identity: Identity) {
        @Volatile
        var read = 0L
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

    /** Open [path], one of the pair, to read: [Broken] when it is gone or not the file selected. */
    fun open(path: String): InputStream {
        val index = paths.indexOf(path)
        check(index >= 0 && opened[index] == null) { "not a file of this pair, or opened twice: $path" }
        val want = selected[index]
        val fd = when (val result = RecordingDescriptor.open(path, want.size, want.seconds, want.nanos)) {
            is RecordingDescriptor.Result.Opened -> result.fd
            RecordingDescriptor.Result.Gone -> throw Broken(path, gone = true)
            RecordingDescriptor.Result.Changed -> throw Broken(path, gone = false)
        }
        val identity = try {
            identityOf(Os.fstat(fd))
        } catch (e: ErrnoException) {
            RecordingDescriptor.close(fd)
            throw Broken(path, gone = false)
        }
        val entry = Opened(fd, identity)
        opened[index] = entry
        return PairInputStream(path, entry)
    }

    /**
     * [path]'s entry is written, its stream not closed yet: every byte of the file selected was read, its descriptor
     * still says so, and its name still leads to it.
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

    /** Both names still lead to the files read, unchanged: [Broken] at the first that does not. */
    fun verifyBoth() {
        for ((index, path) in paths.withIndex()) {
            checkName(path, opened[index] ?: throw Broken(path, gone = false))
        }
    }

    /** [verifyBoth] as a yes or no, for a check that cannot throw. */
    fun stands(): Boolean = try {
        verifyBoth()
        true
    } catch (e: Broken) {
        false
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
