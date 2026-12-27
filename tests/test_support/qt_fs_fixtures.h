// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DSD_NEO_TEST_SUPPORT_QT_FS_FIXTURES_H
#define DSD_NEO_TEST_SUPPORT_QT_FS_FIXTURES_H

/* File system fixtures for the Qt tests that mean the same on every platform: a symbolic link (QFile::link() makes a
   shortcut on Windows) and a file or folder this process may not read or write (QFile::setPermissions() only sets the
   read-only attribute there, which a folder ignores). */

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QString>
#include <QtLogging>

#ifdef _WIN32
#include <string>
#include <windows.h>
// After windows.h, which it needs.
#include <aclapi.h>
// Its leftovers from 16-bit Windows are ordinary words here.
#undef near
#undef far
#undef small
#endif

/** Make @p link a symbolic link to @p target. Windows lets a user make one in Developer Mode, or as administrator (the
    CI runners); where it does not, the test fails and this says why. */
inline bool
dsd_test_qt_symlink(const QString& target, const QString& link) {
#ifdef _WIN32
    // Backslashes: the target is kept as it is given, and one with slashes leads nowhere.
    const std::wstring to = QDir::toNativeSeparators(target).toStdWString();
    const std::wstring from = QDir::toNativeSeparators(link).toStdWString();
    const DWORD folder = QFileInfo(target).isDir() ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
    if (CreateSymbolicLinkW(from.c_str(), to.c_str(), folder | SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE)) {
        return true;
    }
    if (GetLastError() == ERROR_PRIVILEGE_NOT_HELD) {
        qWarning("this account may not make symbolic links: turn on Developer Mode to run this test");
    }
    return false;
#else
    return QFile::link(target, link);
#endif
}

/** Make @p link a symbolic link to the folder @p target, which is gone by the time this returns. Windows makes a link to a
    folder or to a file by what is there when it is made. */
inline bool
dsd_test_qt_symlink_to_gone_folder(const QString& target, const QString& link) {
    return QDir().mkdir(target) && dsd_test_qt_symlink(target, link) && QDir().rmdir(target);
}

/** Takes this process's read or write access to a file or a folder away until restore(). Writing a folder is adding,
    replacing or removing an entry of it. applied() says the platform took the change; a privileged process (root) can
    pass it all the same, so a test whose result depends on it still probes. */
class DsdTestDeniedAccess {
  public:
    enum class Access { Read, Write };

    DsdTestDeniedAccess(const QString& path, Access access) : m_path(path) {
#ifdef _WIN32
        m_applied = deny(access);
#else
        m_before = QFile::permissions(path);
        QFileDevice::Permissions now = m_before;
        now &= access == Access::Read ? ~QFileDevice::Permissions(QFileDevice::ReadOwner | QFileDevice::ReadUser
                                                                  | QFileDevice::ReadGroup | QFileDevice::ReadOther)
                                      : ~QFileDevice::Permissions(QFileDevice::WriteOwner | QFileDevice::WriteUser
                                                                  | QFileDevice::WriteGroup | QFileDevice::WriteOther);
        m_applied = QFile::setPermissions(path, now);
#endif
    }

    ~DsdTestDeniedAccess() { restore(); }

    DsdTestDeniedAccess(const DsdTestDeniedAccess&) = delete;
    DsdTestDeniedAccess& operator=(const DsdTestDeniedAccess&) = delete;

    bool
    applied() const {
        return m_applied;
    }

    /** Give the access back. False when that failed; a second call does nothing. */
    bool
    restore() {
        if (!m_applied) {
            return true;
        }
        m_applied = false;
#ifdef _WIN32
        const bool ok = set_dacl(m_before);
        LocalFree(m_descriptor);
        m_descriptor = nullptr;
        return ok;
#else
        return QFile::setPermissions(m_path, m_before);
#endif
    }

    /** Leave the access taken away: dsd_test_qt_give_access_back() returns it, also after the file was renamed. */
    void
    leave() {
        m_applied = false;
#ifdef _WIN32
        LocalFree(m_descriptor);
        m_descriptor = nullptr;
#endif
    }

  private:
#ifdef _WIN32
    bool
    set_dacl(PACL acl) {
        std::wstring name = m_path.toStdWString();
        return SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, acl,
                                     nullptr)
               == ERROR_SUCCESS;
    }

    bool
    deny(Access access) {
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            return false;
        }
        QByteArray user(256, '\0');
        DWORD size = 0;
        const bool known =
            GetTokenInformation(token, TokenUser, user.data(), static_cast<DWORD>(user.size()), &size) != 0;
        CloseHandle(token);
        std::wstring name = m_path.toStdWString();
        if (!known
            || GetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                     &m_before, nullptr, &m_descriptor)
                   != ERROR_SUCCESS) {
            return false;
        }
        const bool folder = QFileInfo(m_path).isDir();
        EXPLICIT_ACCESS_W entries[2] = {};
        for (EXPLICIT_ACCESS_W& entry : entries) {
            entry.grfAccessMode = DENY_ACCESS;
            entry.Trustee.TrusteeForm = TRUSTEE_IS_SID;
            entry.Trustee.ptstrName =
                reinterpret_cast<LPWSTR>(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid); // the API's own form
        }
        entries[0].grfAccessPermissions = access == Access::Read
                                              ? FILE_READ_DATA
                                              : FILE_WRITE_DATA | FILE_APPEND_DATA | (folder ? FILE_DELETE_CHILD : 0);
        // What is in the folder may not be removed or replaced either.
        entries[1].grfAccessPermissions = DELETE;
        entries[1].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT | INHERIT_ONLY_ACE;
        PACL denied = nullptr;
        const ULONG count = folder && access == Access::Write ? 2 : 1;
        const bool ok = SetEntriesInAclW(count, entries, m_before, &denied) == ERROR_SUCCESS && set_dacl(denied);
        LocalFree(denied);
        if (!ok) {
            LocalFree(m_descriptor);
            m_descriptor = nullptr;
        }
        return ok;
    }

    PACL m_before = nullptr;
    PSECURITY_DESCRIPTOR m_descriptor = nullptr;
#else
    QFileDevice::Permissions m_before;
#endif
    QString m_path;
    bool m_applied = false;
};

/** Give a file DsdTestDeniedAccess::leave() left without access back to its owner, under the name it has now. */
inline bool
dsd_test_qt_give_access_back(const QString& path) {
#ifdef _WIN32
    // An empty list that takes in the folder's: what the file had before.
    ACL inherited = {};
    std::wstring name = path.toStdWString();
    return InitializeAcl(&inherited, sizeof inherited, ACL_REVISION)
           && SetNamedSecurityInfoW(name.data(), SE_FILE_OBJECT,
                                    DACL_SECURITY_INFORMATION | UNPROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                    &inherited, nullptr)
                  == ERROR_SUCCESS;
#else
    return QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif
}

/** Whether @p path is its owner's alone. On Windows the mode bits do not say: a file there takes its folder's access
    list, and the app's folder is the user's own. */
inline bool
dsd_test_qt_owner_only(const QString& path) {
#ifdef _WIN32
    return QFileInfo::exists(path);
#else
    return !(QFile::permissions(path)
             & (QFileDevice::ReadGroup | QFileDevice::WriteGroup | QFileDevice::ExeGroup | QFileDevice::ReadOther
                | QFileDevice::WriteOther | QFileDevice::ExeOther));
#endif
}

#endif
