<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Decryption profiles

A decryption profile is made in the desktop window or the Android app. On a computer the terminal program uses the
window's profiles when it starts a saved system or a scan list, and **Systems... → Edit...** there chooses one; it can
neither make nor change one.

Choose **Decryption keys** in a saved system or scan entry. Profiles have stable
references and can be shared across sites. A profile selects one of these modes:

| Mode | Effect |
| --- | --- |
| Automatic keys | A managed collection or attached decimal/hex key CSV. Received identifiers select material where supported. An empty collection supplies no keys. |
| Direct override | Explicit channel/session material; disables automatic key loading. |
| No keys | An explicit empty set, distinct from inheriting another scope. |
| Advanced vendor mode | Standalone DMR keystream processing; stop and restart to change it. Scan and live replacement are unavailable. |

P25 supports received-ID collections including DES/RC4, AES and Phase 1 TDEA.
DMR additionally supports Basic Privacy, legacy destination lookup and up to 256
group-to-key-ID overrides. An unavailable or incompatible mapped key falls back
to the received ID; private radio IDs never use group mappings. NXDN scrambler,
DES and AES selection follow their respective decoder paths, including supported
destination/default fallbacks. dPMR uses a direct scrambler. M17 offers stream
scrambler seeds of 8/16/24 bits and AES of 128/192/256 bits. D-STAR and YSF do not
offer user-key decryption profiles. Signature verification is a separate feature.

Managed key IDs are hexadecimal; legacy destination IDs are decimal. Material is
masked, and an empty replacement field retains an existing value. Changing its
format requires replacement material. Hex material may be pasted grouped: spaces,
`-` and `:` separators and a leading `0x` are ignored. Decimal keys (Basic
Privacy, scrambler) and advanced vendor modes keep their exact forms. The P25
Simulcast preset uses P25 profiles. The library validates occupied keyring
indices, including AES segments and legacy destination hashing, and rejects
collisions. It does not turn the decoder's flat keyring into an algorithm-namespaced
database. Use separate profiles for incompatible collections. Attached legacy CSVs
retain their existing importer semantics; edit those files or build a replacement
managed collection explicitly. An attached key CSV with data rows none of which
loads is refused when the profile is saved or a restored profile compiles ("The
attached key CSV is not a valid key file. Replace it in Imported files."); a file
with only its header, or with some good rows, is taken. Saving a profile, and
restoring one when the app starts, reads its attached key CSV in full on the
editor's thread, so a very large key file can pause the editor briefly.

## Add a P25 AES-256 key

1. In the saved system's **Decryption keys**, choose **Create profile** (or
   **Manage profile**). Set Protocol to P25, Key selection to **Automatic keys**
   and **Manage keys here**.
2. Choose **Add key** and the format **AES-256 · 64 hex digits**.
3. Enter the key ID in hex as Monitor → Decryption shows it under **Call key ID**;
   **Manage matching key** there fills it in. The field shows the decimal value.
4. Enter the 64 hex digits as key material. **Show** reveals them; the field
   counts a short key and names the format a 32-, 48- or 64-digit key needs.
5. Choose **Use this key**, then **Save profile**.
6. Attach the profile: select it in the saved system's Decryption keys, or, while
   that system runs, choose **Use for <system> on future starts** in Monitor →
   Decryption. Apply it there as well to use it in the running session.

A profile holds any number of keys. Key IDs are 0000–FFFF for P25 and NXDN and
00–FF for DMR. An AES key also fills ID+0x101, +0x201 and +0x301 (one cell per 16
hex digits), so AES keys whose IDs differ by 0x100, 0x101, 0x200, 0x201 or 0x301
can share keyring cells; such keys cannot be in one profile, and the editor names
the key they clash with. Put them in separate profiles.

Monitor → Decryption → **Advanced: session direct override** lasts for the running
session only and is cleared at Stop. **Save as profile…** opens a new Direct
override profile holding the typed key, written nowhere until **Save profile**;
the saved profile is then selected in the sheet, ready to apply or to use for the
running system's future starts.

Advanced DMR modes include TYT Basic/PC4/Enhanced, Retevis RC2, Baofeng PC5,
Connect Systems EE72, Kenwood, Anytone, static keystream and Vertex CSV. The editor
states the input width and scope; TYT Basic requires simplex reception. A static
keystream is checked as the decoder reads `-S`: a `:` field that is there but empty
(`8::AA:3`), a spec past 511 bytes or a NUL character is refused when the profile is
saved or a restored profile compiles, and the message names the reason
("Static keystream: a ':' field is empty (format bits:hex[:offset[:step]])."). A
Vertex CSV path that is empty or holds a control character is refused before the
file is opened; reselect the file in Imported files. Kenwood, Anytone and the static
keystream apply one at a time, the last one given: a `-9`, `-A` or `-S` in the extra
decoder arguments, which follow the profile's, replaces the profile's key of those
three. These helpers do not all use the standard keyring or talkgroup map. Force privacy and
missing-algorithm fallback are separate from choosing key material. Inherit and
Use received identifiers have different meanings in a scoped profile.

Monitor decryption details show each observed slot's algorithm, signaled/effective
ID, key source, fallback and availability. **Key material available** does not
claim verified successful decryption. Last-observed information remains labeled as
such. Changing material invalidates old availability until the resolver reevaluates
it. Talkgroup policy remains separate: supplying a key does not unblock an excluded
talkgroup. Talkgroup details link to a matching collection entry or supported DMR
override; a P25 group action never silently replaces received signaling.

Live changes stay Pending until the decoder returns a retained result. Defaults
update the baseline beneath explicit scan profiles. An active-target change is
checked against target ID, tuning generation and key epoch, survives that target's
next visit, and leaves other targets intact. Preparation failures and stale requests
leave the prior configuration in place. Vendor processing requires a restart.
Applying an unchanged direct draft submits no command. Saving a profile changes
future starts; apply it explicitly to update a running session. A changed saved
revision is identified separately from the revision currently loaded.

Profiles are stored **unencrypted**: on Android in app-private `decryption_profiles.json` with
private generated CSVs under `decryption/`, on a computer in the folder of your saved lists (below). Android's own
backup remains disabled. A profile leaves the device only inside the passphrase-encrypted backup the user
exports from Settings → Backup ([backup and restore](../android/README.md#backup-and-restore)).
The backup carries each profile's definition, key material included, plus the key,
mapping and vendor CSVs it names from the file library, never its generated files.
The restoring app compiles every profile again at its next start; a profile that
cannot compile there stays listed, and a start that uses it is refused with
"Open this decryption profile and save it again."
Each profile carries an opaque reference the decoder shows beside a call's key
source: 1 to 63 letters, digits, `_` or `-`, not starting with `-`. A stored
profile whose reference is anything else (a hand-edited file, a character the
decoder cannot read among them) is kept as it is but not used: a start or a live
apply that names it is refused with the same sentence, and saving the profile
gives it a fresh reference. A start whose arguments the decoder's own check
refuses, where the argument came from the profile (its vendor options or its
reference), is refused with that sentence too; the same option typed in a
source's or the app's extra decoder arguments is named by its place there.
The app-private profile file is trusted as written, like the app's settings: a
hand-edited compiled profile whose values are well-formed is used as stored.
Restored backups never carry a compiled form, so they are compiled again.
Existing direct keys migrate from `saved_systems.json` only after their profile is
saved successfully. A saved system whose profile cannot be made (its attached key
CSV is refused, say) keeps its legacy settings and is tried again at the next start;
the other systems migrate. Public model rows, snapshots, history and diagnostics contain
metadata and opaque references, never material. Outside that backup, private
configuration must not be exported, and the generated `decryption/` and scan CSVs
never leave the device. QString/QML copies cannot guarantee memory erasure: the
UTF-8 copy the editor makes to check a static keystream is its own buffer and is
wiped, but the text the editor holds and every copy of it are implicitly shared
strings and are not.
Removing a profile requires removing its saved and active-session references first;
attached profile files must be reassigned before removal from the file library.

On a computer the profiles are in `library/decryption_profiles.json`, beside the default config file
([Your saved lists](config-system.md#your-saved-lists)). Never attach that folder to a report. The generated
key files are in `library/decryption/`,
in a folder for each profile. Removing a profile there removes its generated key files.
Generated key files that no profile, system or scan list mentions any more, such as those
of earlier saves or of a program that ended while it was saving, go when the window starts
the next time, once they are more than an hour old and no session uses them. Files that you
attached stay, and so do the generated key files from before the library was made, which are in the
window's own `decryption/` folder. When it cannot be told whether a save or a removal went
through, or when something of the lists was lost or cannot be read, no key file is removed.

Imported files → Channel decryption profiles shows each channel’s configured key
source, protocol, identifier policy and DMR mapping scope, without exposing key
material. Inherited rows use the defaults of the session starting the map.

Channel-map imports resolve companion key/group/map files into app storage and
validate the complete bundle before publication. Failed updates retain the old
bundle. See [CSV formats](csv-formats.md) and [scan scope](trunk-scan.md).
