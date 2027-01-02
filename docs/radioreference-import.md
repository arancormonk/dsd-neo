# RadioReference Import

dsd-neo can build a system's trunking data straight from the
[RadioReference.com](https://www.radioreference.com/) database instead of asking you to hand-write
CSVs: browse to a system by zip code, by country/state/county, or by its system ID, pick the site
(a trunked system with only one is picked for you), and it generates the talkgroup list and — where
the protocol needs one — the channel map, in the same formats `docs/csv-formats.md` describes.

Both frontends have it, over one shared runtime client (`include/dsd-neo/runtime/radioreference.h`)
and one shared policy module (`include/dsd-neo/runtime/radioreference_import.h`):

- **Android / Qt.** The generated files land in the imported-files library like any other import, and the
  add-system wizard opens with the frequency, the decode flag and both files already filled in.
- **Terminal UI.** The generated files land in the imports directory next to your config file, the import is applied to
  the running session immediately, and it becomes a saved system. See [Terminal UI](#terminal-ui).

On a computer both use the same imports directory and the same [saved systems](config-system.md#your-saved-lists): a
system that one of them imports can be started in the other.

## Site position metadata

The runtime SOAP client exposes site `lat` and `lon` in degrees and `range_mi` in miles.
`has_position` is true when latitude and longitude are present and valid: latitude within
[-90, 90] and longitude within [-180, 180]. The `(0,0)` placeholder means no position;
zero latitude or longitude alone is valid. Missing, nil, malformed or out-of-range coordinates
become zero and clear `has_position`, while the site's frequencies remain available for import.
Coverage range is optional: absent or invalid values become zero without discarding valid
coordinates. Consumers must check `has_position` before using the coordinates as a position.

Decimals use an optional sign, digits, and an optional dot followed by fraction digits,
independent of the process locale. Exponents, commas, whitespace and nonfinite values are
not accepted. This metadata does not change site selection or saved-system grouping.

## Requirements

- **Your own RadioReference premium subscription.** Every user authenticates with their own
  credentials. Nothing is shared or pooled, and dsd-neo does not subsidize accounts.
- **An application key** (see below).
- A build with **libcurl and expat** available. Both are auto-detected; the Android and Windows
  presets require them (`DSD_REQUIRE_CURL=ON`, `DSD_REQUIRE_EXPAT=ON`). Where either is missing the
  feature reports itself unavailable and every entry point is hidden rather than failing later.

## The application key

RadioReference issues one key per *application*, separately from your account. dsd-neo can carry a
project key baked in at build time, and **the baked key is authoritative**: a build that carries one
never asks the user for a key and never lets one be substituted. The key fields stay hidden in both
the import screen and Settings, sign-in is just the RadioReference username and password, and an
auth failure names only those two as possible culprits.

In a build without a baked key the import screen and Settings both offer the key field, and the
entered key is stored in the app's settings.

The two do not mix. A key stored under a keyless build is *ignored*, not merged, once a keyed build
is installed over it — the app's settings are shared between builds, and a leftover override that
outranked the working baked key would fail every request with no in-app way to reach it. It is left
in place rather than erased, so a keyless build run later still finds it.

The trade-off is deliberate: in a keyed build there is no in-app recovery if the project key is
revoked or exhausts its quota. Recovering means shipping a build with a new key.

Baking one in:

```bash
DSD_RR_APP_KEY=<key> cmake --preset dev-release      # or any other preset
DSD_RR_APP_KEY=<key> cmake --preset android-app
```

`DSD_RR_APP_KEY` is a CMake cache variable with an environment-variable fallback. Prefer the
environment form shown above: `-DDSD_RR_APP_KEY=<key>` writes the value in plaintext into
`build/<preset>/CMakeCache.txt`, while the environment route keeps it out of the build tree. The
value is substituted into a generated C source file, so it must match `^[A-Za-z0-9._~-]+$`;
configure fails otherwise. Leave it unset and the app prompts for a key instead.
`DSD_RR_APP_KEY` is read at the top level of `CMakeLists.txt` with no preset and no platform guard, so it
applies to any preset — a terminal-only build bakes a key exactly the same way the Android one does.

**A baked key is not a secret.** It is extractable from any shipped binary with `strings`. Keeping
it out of the repository protects the repository, not the artifact.

CI takes the key from the GitHub repository secret `RADIOREFERENCE_APP_KEY`. Today only the
`Configure (android-app)` step is given it, because that is the only job that ships an artifact; any other
job could take it the same way. An unset secret expands to the empty string, which is a valid build that
prompts.

To request a key, sign in and apply at
<https://www.radioreference.com/account/api/apply>. An active premium subscription is required on
the applying account, and RadioReference staff review each request by hand, so allow lead time.
Describe your use concretely — a tool a user runs alongside their scanner, each user authenticating
with their own premium credentials, is squarely the sanctioned case.

## Credentials

- The **username** and, in a build without a baked key, the **application key** persist. The Qt app keeps
  them in its own settings store (`Settings → Account → RadioReference`); the terminal UI keeps them in the
  config file under `[radioreference]` (`docs/config-system.md`). The key row is offered only where the
  user is the one who has to supply a key — see [The application key](#the-application-key).
- The **password is held in memory** for the app session, and dsd-neo keeps it no longer unless you turn on
  [Remember password](#remember-password-android) in the Android app. The desktop app and the terminal UI never
  write it to disk. It is never logged, and never reaches a status line or an error message. Clearing it from
  memory is best effort: the
  app scrubs the native copies it owns, but the copies Qt and the Android runtime make on the way
  (QML and Java strings) cannot be wiped on demand and go when the runtime frees them.

### The two sign-in forms (Qt and Android)

The import screen's credentials card and **Settings → Account → RadioReference** are the same sign-in
form: username, password (with **Show**), the application key only in a build without a baked one,
**Check account**, and a result line under it. The Settings row names the fields that build asks for:
"Username and password", or "Username, password and application key".

Both forms share one held password, which the app keeps and neither form shows:

- The password field starts empty each time its screen opens and is cleared and masked again when the account check accepts the password and when the
  screen closes. While it is empty and a password is held, it reads **Entered for this session**, or **Saved on
  this device** for a remembered one.
- Leaving the field empty keeps the held password; typing a new one replaces it. **Check account**
  with the field empty checks the held password.
- A password belongs to the username it was entered with: changing the username drops it, so it is never sent with
  another name. After correcting a mistyped username, type the password again. One typed before any username stays.
- **Show** reveals what you typed and keeps you in the field; it never submits a check.

The account is checked (`getUserData`) when a field you finish makes the sign-in complete, or when you
tap **Check account**. A field you leave unchanged does not check again, and one tap sends one check.
An expired premium subscription is reported as such, rather than surfacing later as an opaque failure.
The result line shows only the verdict for the current username and password (it resets when either
changes, and a later search that RadioReference refuses changes it too); on the import screen a failure
is reported in the notice line at the top instead, and the credentials card stays open until the check
has an answer.

### Remember password (Android)

**Remember password** on the sign-in form is off until you turn it on. With it on, an import, a refresh and
**Check account** work after the app restarts without asking for the password.

- The password is saved only after RadioReference has accepted it: at once when you turn the switch on after a
  successful check, otherwise at the next one. The password field reads **Saved on this device** once that is done;
  an app closed in the moment before keeps what it had.
- It is encrypted (AES-256-GCM) with a key made in the Android Keystore, which the app cannot read out, and only
  the encrypted form is stored, in the app's private no-backup folder. When the Keystore does not work, the
  password is not saved and the form says so; it is never stored in plain text. Reading it asks for no screen lock
  or fingerprint, so what protects it is the phone's own lock and app sandbox.
- It is bound to the username it was accepted for and opens for no other.
- Turning the switch off, **Forget password**, and changing or clearing the username delete it at once.
  **Forget password** also drops the password held for this run. If the file cannot be deleted, the form says so and
  keeps offering **Forget password**.
- It is in no backup: not the app's own, not Android's, and not a phone-to-phone transfer. After moving to
  another phone, or restoring a backup made with another username, the switch is off and the form asks again.
- A saved password that cannot be opened at a start is left alone when the fault may pass, with a note in the
  form, and removed when it is damaged or another account's. Either way the switch reads off. One that was left alone
  is tried again at the next start, and the switch comes back on when it opens; otherwise turn it on again.
- When RadioReference refuses the saved password, the app stops using it and the form asks for a new one. The
  saved copy stays until a sign-in is accepted or you forget it, since a rejected application key may be answered in
  the same words.

The desktop app has no such switch: it keeps the password for the session only.

### Password managers (Android)

Both forms are offered to the device's autofill service (a password manager such as Bitwarden,
KeePassDX, Google Password Manager or 1Password), as a username and a password field. The application
key is never offered. This has been verified with KeePassDX. Bitwarden, Google Password Manager and
1Password are expected to work, based on how their documentation says they read a form, but this has
not been proven yet.

- Tap the username or password field and the service offers its saved logins. Picking one fills both
  fields and checks the account once.
- After RadioReference accepts a sign-in the service may offer to save it, or to update a saved one. That
  copy is the password manager's, kept under its own rules, and separate from **Remember password**. A password
  dsd-neo itself had saved is not offered to it.
- The suggestions appear in the service's own dropdown, not as chips in the keyboard: the keyboard only
  offers suggestions for the field it is typing into, and Qt's text input is not one Android can
  describe to it.
- Logins are matched to the app (`androidapp://io.github.arancormonk.dsdneo`), not to
  radioreference.com, because the app cannot prove it speaks for that website. A login saved from the
  website is not matched automatically; pick it through the service's own search or vault entry.
- An open dropdown moves with its field when the screen rotates, the form scrolls or the app's window moves,
  once the field stops moving.

The desktop Qt app has the same forms without the password-manager link.

## Finding a system

The import screen is a drill-down with two stages, and shows one or the other, never both:

- **Find** — the credentials form, the search controls (zip / browse / system ID) and the results
  list. Searching again from here replaces the results.
- **The system** — its sites, talkgroup summary, import options and preview. Loading a system
  replaces the find stage; a `‹ All systems` row (`‹ Search` when no list was fetched) is the way
  back to it. The results list survives that, so importing several systems from one search is a
  tap each.

A zip code or system ID you typed stays in its field when you leave the screen (its Back, the system
Back) and is there on the next visit, with the zip or system ID tab still selected; a loaded system
and the browse picks do not carry over. A finished import clears the query.

RadioReference identifies each site by a database site ID, and an import records it so a later refresh or update
finds the same site. A site whose ID RadioReference also lists for another site of the system cannot be told apart
from that site, so it is not imported, in the app or the terminal UI: "RadioReference lists another site with this
site's id, so it cannot be told apart." The same holds for a conventional repeater. Such a site reads
**Cannot be told apart** in the site list and cannot be ticked; when every site of a system reads so, the screen
says that none can be imported. A site with no ID imports, and
is recorded as having none (0): it takes its county from the import, but no later update can find it, and a channel
map that includes it cannot be refreshed (its channels would be lost).

## Saved sites in Qt and Android

A trunked system's sites are ticked, one or several. One site is imported as one saved system, named
after the system. Two or more are saved as one system per site, grouped on one card on Home, which is
what [GPS roaming](#gps-roaming-android) switches between. **Select all** ticks every site (**Select N
shown** while the site search filters the list, adding only the sites shown to those already ticked) and
**Clear** unticks them all. The first site ticked is the one the setup wizard shows.

The setup wizard saves one row per site with its own frequency and channel map, using the source and tuner
settings you choose. Frequency, protocol and channel/group CSV edits in that wizard apply to the first site; the
other sites retain their individual import settings. Before saving, the wizard checks that every site would
start as saved on that source; a site that would not (a TETRA site on an audio source, say) is named with the
reason, and nothing is saved. The sites are saved together: if the save fails, none of them is added and Save
can be tried again without making copies. A site whose protocol or channel/group CSV you edited, or whose
frequency you changed to one RadioReference does not list for that site, is saved without its RadioReference
site, site name and position; it keeps the place the import gave (see [Editing a saved site](#editing-a-saved-site)). A single-site import records the
same site identity. Identity uses RadioReference's database site ID, not the RF site number.

The talkgroups are the system's, not a site's: RadioReference lists them for the whole system, and its
talkgroup record names no site. So the sites of one import share one talkgroup list, `<System> group.csv`,
and each site keeps its own channel map, `<System> — <Site> chan.csv`. A talkgroup you change while
listening to one of them changes for all of them. An import of all 300 sites of a statewide system is 300
channel maps and one talkgroup list. The app notes each file before it writes it, so files left behind by an
app stopped in the middle of an import are removed the next time it starts. That note is rewritten once per
file: on a synthetic 300-site system the save took 191 ms, about 60 ms of it the notes, and at 1000 sites
1.37 s, about 500 ms of it the notes (a debug build).

The preview describes the whole batch: the decode modes, the channel maps and the talkgroup list it
generates, the system's warnings once and each site's own warnings under the site's name. A site that
cannot be imported (one that lists no frequency to start on, say) blocks the import and is named. For a
P25 system with both simulcast and standard sites, **Simulcast (LSM/QPSK)** is a choice: **Follow each
site's record** (the default), **Standard P25 at every site** or **Simulcast at every site**.

Under the wizard's **Edit**, **Import from RadioReference…** updates the one system being edited, so it
takes one site, and a tap moves the choice. To add sites to a saved system, use **Add sites** (below).

### Adding sites to a saved system

**Add sites…** in a system card's **More** menu, and **+ Add sites from RadioReference** at the foot of its site
chooser, add more sites of the same system to that card without going through the setup wizard. They are offered
for a system whose sites came from RadioReference and whose first site trunks, in a build with RadioReference
support, and are unavailable while an Update from RadioReference or another RadioReference request runs. Signed
out, the account screen opens instead; sign in, then choose Add sites again.

The import screen opens on that system. Sites already on the card, on any receiver, read **Saved** and cannot be
ticked, and Select all leaves them out. A site whose site ID RadioReference lists for another site too reads
**Cannot be told apart**, whether or not the card holds that ID: it cannot be ticked, Select all and the count
leave it out, and when no other site is left the screen says "No other site RadioReference lists for this system
can be added." (Such a site reads the same in any import, trunked or conventional, since no import takes it.) A
site RadioReference gives no ID reads **No RadioReference ID** here and is left out the same way: with no ID it
cannot join the card. The new sites take the card's receiver and settings from its first site, also on a card
whose sites use more than one receiver: the source and the device, gain, PPM, hang time, bandwidth, bias tee,
extra decoder arguments, the key list, single key and decryption profile, the P25 band plan, the alias list and
whether talkgroup changes are remembered. They do not take its avoid setting, its Tier III channel overrides or
the radio controls you saved while listening to it (squelch, modulation, a decode mode), which belong to that
site. They use the card's talkgroup list, the first one a site of the card has, so they decode with the same
talkgroups and your changes to them; only when no site of the card has one is a list generated, and then the
listening-policy choice is offered. Each new site is named "<Card> — <Site>". The preview says what they copy:
"New sites use <receiver> and the settings of <site>.", naming the first site's receiver and the first site.

Every new site is checked to start as saved before anything is saved, and the sites are added together or not at
all. If the card changed while you were choosing (a site was removed, another talkgroup list was attached, or
the first site's receiver was changed), nothing is added and the screen asks you to review again. When the sites
are added, the card's site chooser opens with "Added N sites.", and GPS roaming can switch to them from then on,
in a session started on their receiver.

An import fills the wizard's **Channel map** and **Talkgroups** rows with the files it generated. When it
generates none for a row (a TETRA system that lists no talkgroups, a single conventional repeater), that
row is emptied if it held a file an earlier import generated, so a system never keeps another system's
files. A file you picked yourself stays only while you are editing that saved system; a new system and
each site of a per-site import keep only the files their own import generated. A bandwidth that cannot
decode TETRA is emptied too, so a TETRA import runs at 72 kHz.

Home groups sibling sites under one card with an **n sites ›** chooser. Sites group by RadioReference system
alone, whatever receiver each is saved on: a system whose East site is saved on a dongle and West site on an
rtl_tcp server is one card with both sites. A card whose sites use more than one receiver names the receiver of
the site it shows (the one site you have not avoided, when only one is left, else its first site) and adds
"Sites use N receivers". While Settings → **Receiver** names an app receiver, every site saved on a radio (an
RTL-SDR, an rtl_tcp server or an Airspy) starts on the app receiver ([App receiver](../android/README.md#app-receiver))
and the receiver the card names reads "Saved on …"; a site on another source (SoapySDR, TCP or UDP audio, a file)
keeps its own input. The grouping does not change. In the site chooser each site's **Receiver** button names the
receiver the site is saved on. Two copies of one site on one card are told apart by their receiver ("North · RTL-TCP
192.0.2.10:1234"), or by number when every copy is on the same receiver ("North (2)"); copies on more than one
receiver, with two or more on one of them, are told apart by both ("North · USB (2)"). A number skips any name the
card already shows: with sites named "North", "North" and "North (1)" the copies read "North (2)" and "North (3)".
A limit: a site whose own name already looks like one of these labels ("North (2)", "Valley · USB") can still read
the same as a label the app makes for another site, in a list or on a pin. Rename the site to tell them apart.
A card for several sites
takes its name from the system, without the " — Site" a per-site import added. A system an older version showed
as one card per receiver shows as one card after the upgrade; when more than one of those cards was pinned, the
first pin is kept. **Use my location** requests a foreground fix, names the nearest eligible saved site in this
system, and orders the available sites by distance. Avoided sites appear last; sites without coordinates are
explained and cannot be ranked. Distances appear in miles by default. Enable **Settings → Units → Use metric
units** to display kilometers. The preference updates distances and location accuracy immediately. The chooser
labels a saved fix and shows its reported accuracy; when that accuracy could change the nearest-site ordering,
it says so. Distances are measured on the WGS84 ellipsoid, the model GPS uses. Missing `(0, 0)` coordinates and
nonfinite or out-of-range values never participate in distance calculations. The avoid switch is saved locally.
Re-import older saved sites to pick up corrected position metadata.

**Listen to nearest site** starts while Idle. While listening, **Stop and switch to nearest** uses the named
site; it indicates when you are already listening to that site. The nearest site is chosen from every site of
the card you have not avoided, whatever receiver it is saved on; on a tie the first saved wins. Each site's
**Stop and switch** also remains available. A site that cannot start (a site saved on SoapySDR, or an rtl_tcp
site whose host or port is not valid, say) is refused before anything stops: the session you are listening to
keeps running and the chooser says why. Otherwise a switch stops the session, waits for confirmed Idle, and
starts the selected saved UID with that site's files. Any intervening pointer, keyboard, shortcut or wheel
action cancels the pending restart. There is no live hop between sites: tuning alone would retain the old site's
channel and group files, including site-specific DMR LCN maps. GPS roaming (below) switches the same way, with a
full stop and start.

Site location requests accept fixes at most 30 seconds old and finish without reverse geocoding.
An accurate recent cache can complete immediately; otherwise Android requests a fresh fix and allows
up to 20 seconds for a more accurate provider before using the best current result. Precise foreground
location is offered when the site chooser first requests permission, with approximate access still usable.
If approximate access was already granted, it is respected; precise location can be enabled in Android's
app permission settings. GPS participates when precise access is granted. No background location is requested.
During a lookup the nearest-site action is disabled. A failed refresh labels any saved location still in use.

### Changing a site's receiver

**Receiver** on a site's row in the site chooser, and **More → Receiver…** on a card with one site, move that
site to another receiver without opening the editor. The site stays on its card and keeps its RadioReference
identity. They are offered for a site saved on an RTL-SDR, an rtl_tcp server or an Airspy; a site on another
kind of source (SoapySDR, TCP or UDP audio, a file or a replay) shows its source and is changed in its editor.
The sheet offers **RTL-SDR**, **RTL-TCP** and **Airspy**, with each one's own fields (the dongle's serial, empty
for any dongle; the server's host and port; the Airspy's settings, its own bias tee among them). It has no **As
saved** and no switch for the RTL bias tee that Settings shares: the site's PPM and RTL bias tee are shown for
reference and stay as they are. The kind the site is on starts from the site as it is (an Airspy site with no
settings of its own is any Airspy, with its defaults; an rtl_tcp site whose stored port is missing, malformed, zero
or negative opens with the port empty, so **Save** asks for one, and one whose port is above 65535, such as 70000,
opens with that port and its range error). For a kind the site is not on, the fields start from what the site kept
from an earlier switch, else from that kind's fields in Settings → **Receiver**, else empty; the dongle serial is
cleared when the site leaves RTL-SDR, as in the editor. A limit: a site first saved on another source by the setup wizard keeps the
wizard's example rtl_tcp server (`192.168.1.10:1234`), and the sheet offers that server when you switch the site to
**RTL-TCP**. Change it there before saving. The change applies at the next start: a session that is running keeps its receiver. While Settings → **Receiver**
names an app receiver the sheet says so, since starts use the app receiver until it is set back to **As saved**.

Everything else about the site stays: its tuner gain, PPM, bias tee, bandwidth, hang time, the radio controls
saved while listening, extra decoder arguments, files, keys, avoid and name. A scan list holding the site keeps
its own receiver. The change is refused, with the reason and nothing saved, when:

- the site's decode options, its extra decoder arguments or the Extra decoder arguments in Settings choose the
  receiver themselves (`-i`, `--iq-replay`, `-r`, `-fU`, `-fB`, `-fP`, or `--airspy-serial` for an Airspy), for
  example "This site's extra options choose the receiver. Edit the site to change it.";
- the site would not start as saved on the new receiver (an Airspy cannot tune its frequency, say);
- another copy of the same site is already saved on that receiver: "North is already saved on this receiver."
  (A copy saved on the same receiver before does not stop a save that leaves the site's stored receiver exactly as
  it was; the sheet writes some values in a standard form, such as an Airspy gain mode in lower case, and a save
  that changes one of those is checked. The other checks still apply.);
- the save fails: "Could not save the receiver."

To change several sites, change each one's row; there is no change for a whole card.

### Removing a site

**Remove site…** on each row of the site chooser removes that site alone, after a confirmation that names it
(with its receiver when the card holds another copy of it). It is offered only while nothing is listening or
starting, and checked again when you confirm: "Stop listening first, then remove the site." Removing a site unpins it; a pinned card moves to another of its sites.

### Editing a saved site

**More → Edit** on a card with several sites opens the site the card shows when exactly one can play, else the
site chooser, where each site has its own edit; the editor's title names the site ("Edit site North").

Editing a saved site's decode mode, channel map, talkgroup list, key list, P25 band plan or alias list, or
saving a decoder preset from the Monitor, clears what it kept from RadioReference: its grouping IDs, avoid, site
name, location and place. A frequency change clears it too, unless the new frequency is one RadioReference lists
for that site: each imported site keeps every frequency RadioReference lists for it, so moving a site to another
of its control channels keeps it on its card. This is membership in RadioReference's list, not a check that the
frequency is an active control channel. Sites imported before this list was kept have none; one **Update from
RadioReference** adds it, and until then any frequency change clears them as before. The same frequency written
another way (851.0125 and 851.01250) is no change. Changing the site's receiver, its name or its avoid keeps its
identity.

Removing a library file a site uses, or replacing a file RadioReference made with your own (**Update from
file**), clears its identity as well. That includes a talkgroup list the sites of an import share: removing it,
or replacing it with your own, clears every site that uses it from the card, and Imports says so before removing
it. To put a site back, edit it and choose **Import from RadioReference…** for its site, which restores its
identity; Add sites adds new systems instead; **Refresh from RadioReference** keeps them, and so does updating a
file you picked yourself, such as a key list. An edit that re-imports the site keeps the new import's details,
and a name made from the site ("System — Site") follows a renamed site. A re-import replaces the identity as a
whole: re-importing the same site keeps its avoid, and importing a different site clears the avoid and replaces
the site name, location and place with the new site's, even when both sites tune alike. A re-import whose
frequency or files you then change by the rule above saves no RadioReference identity, only the place the import
gave. Renaming or avoiding a site preserves them. Older imports with provenance only on the library file show
**Import this site again from RadioReference to enable site grouping** and stay ungrouped; re-importing the site
creates the saved-row identity, which a refresh of the file cannot. Refreshing only a library CSV cannot infer
which saved row represents which site. Manual rows never group.

### GPS roaming (Android)

**GPS roaming** switches to the nearest saved site of the system you are listening to as you move. Turn it on with
the **GPS roaming** switch in the site chooser, under the nearest-site button, or with **Use GPS roaming** on the
**GPS roaming** card in Settings. Turning it on asks Android for precise location. The switch stays on until you turn it off. It belongs to
this phone, so a backup does not carry it; the two distances below are carried. Roaming never stores your location
or writes it to the saved location fix. While it has a usable location, the site chooser shows distances from it
and keeps its order until you reopen it or tap **Use my location**.

Roaming follows a session when all of these hold:

- You started a saved site of a system with two or more sites roaming can use on the receiver that site is saved
  on.
- The site is trunked, trunking is on, and it listens through an RTL-SDR, an Airspy or an rtl_tcp server. TCP or UDP
  audio, files, I/Q replay and SoapySDR never roam, and neither does a trunk scan or a scan list.
- Neither the site nor Settings has **Extra decoder arguments**. A site with its own shows "Not used by GPS roaming:
  this site has extra options" in the chooser and is never switched to. Extra decoder arguments in Settings keep
  roaming from working while they are set: "GPS roaming is off while extra options are set in Settings". Listening
  keeps running with what it started with, so clearing either while you listen turns roaming on only from the next
  start; adding them turns it off at once.
- No talkgroup is held and you have not tuned by hand.

A site roaming can switch to is one of these sites that is saved on the same receiver as the site you started, is
not avoided, has coordinates, and is within **Roam to sites within**. On a card whose sites use a dongle and an
rtl_tcp server, a session started on a dongle site roams only between the dongle sites. That holds while Settings →
**Receiver** names an app receiver too: every site roaming can use starts on the app receiver, but roaming still keeps to the sites
saved on the receiver of the site you started. On a card whose sites use two or more receivers, the site chooser
says which sites roaming uses: "GPS roaming uses the N sites saved on <receiver>." While you are not listening to the
card, it counts the card's receiver that holds the most sites roaming can use. While you are listening to a site of
the card that roaming cannot follow, the chooser says why instead: the site's receiver was changed while you listen
(roaming stays off for the rest of that session, even if you changed it back), or fewer than two sites roaming can
use are saved on its receiver.

The rule: about every 10 seconds the app reads your precise location. It switches when another site is nearer than
the one you are on by at least **Switch when another site is closer by**, plus twice the accuracy Android reports
for the location. That has to hold for at least 3 new readings that span at least 20 seconds. The bigger the
location's uncertainty, the bigger the gap a switch needs. If the site you are on is avoided or has no coordinates,
roaming moves to the nearest usable site with no margin. A reading older than 60 seconds, or less accurate than
1 km, pauses roaming until a better one comes.

Defaults: in miles, **Roam to sites within** is 60 mi and **Switch when another site is closer by** is 1 mi; with
**Use metric units** they are 100 km and 2 km. The choices are 15, 30, 60 or 125 mi (25, 50, 100 or 200 km) and
0.5, 1 or 3 mi (1, 2 or 5 km). A value you picked in the other unit stays as it is and shows converted (100 km as
about 62 mi).

Calls come first. Any call the decoder follows, including encrypted calls and data, makes a switch wait for it to
end: "Waiting for this call to end before switching to …". A switch waits for a call at most 90 seconds. A call
still going after that, or one the decoder never saw end, is cut. On a Hytera XPT site a call can start on the
repeater the receiver is parked on; the pause after such a call (the hang time) reads as no call, so a switch can land
between two of its transmissions. A call the decoder followed to another repeater keeps the switch waiting through it.

A switch works like **Stop and switch**: the session stops, the app waits for Idle, and the new site starts with its
own frequency, files and settings. Nothing you changed only for the old session carries over: a key or gain you
set while listening, and sheets you had open on the Monitor. The Monitor's header shows what
roaming is doing, such as "STAYING · GPS ROAMING" or "WAITING FOR CALL END · GPS ROAMING". Right after listening
starts or a switch, it reads "LOCATING · GPS ROAMING" until the first location fix comes in (at most a minute); a fix
lost after that reads "PAUSED: NO FIX · GPS ROAMING".

What pauses, holds or cancels roaming:

- **Hold TG** pauses it ("Paused while a talkgroup is held"), and so do tuning by hand and turning trunking off. A
  change like that waits until the decoder has applied it ("Waiting for your last change to take effect").
- Choosing a site yourself while listening (a site's **Stop and switch**, or **Stop and switch to nearest**) holds
  roaming on that site: "Holding the site you chose", with **Resume roaming**. Starting a site while nothing is
  listening is a new session, and roaming follows it.
- **Stop** (in the app or the notification), swiping DSD-neo away in Recent apps, turning roaming off, or starting
  something else cancels a switch on its way. A tap, Back, or opening and closing the site chooser does not. While a
  switch stops the old site, which can take a while when call uploads are still waiting, the Monitor keeps **Stop
  listening**: it drops those uploads, cancels the switch and leaves listening stopped.
- Leaving DSD-neo (Home, another app on top, or the screen turning off) forgets the readings collected so far and
  cancels a switch that has not yet started the new site. If the old site had already stopped, listening stays
  stopped and Home says "Roaming did not switch to …. Listening stopped." with **Listen to …** for the site it left.
  Both name the site as the site chooser does, with its receiver or a number where the card holds that site more
  than once.
  A site removed meanwhile is not named: the notice then reads "Roaming did not switch sites", and has no **Listen
  to …** when the site it left is gone.
- Changing the receiver of the site you are listening to (its **Receiver**, or its editor) ends roaming for that
  session, even if you change it back: "Roaming works while listening to a site of a multi-site system". The next
  start lifts that, and roaming then works if that start meets its usual conditions (two or more sites roaming can use
  saved on the receiver it starts from). A change of receiver on the site a switch leaves or on its destination, while the switch
  waits for a call, stops the old site or waits for USB access, drops the switch; if the old site had already
  stopped, Home shows the notice above.
- A switch whose site cannot start as saved (its settings or decode options refused by the start's own checks) is
  refused before the old site stops: the old site keeps listening, roaming shows "Could not switch to …", and the
  readings collected so far are dropped, so a switch needs fresh ones (and is checked again before any stop).
- A switch that cannot start once the old site has stopped shows the usual failure card, and roaming pauses with
  "Could not switch to …". It does not try again by itself.
- If the old site does not stop when asked, it keeps listening and roaming shows "Could not switch to …". The
  readings collected so far are dropped; a switch needs fresh ones, so it can happen again later.

Limits:

- **Only while DSD-neo is on screen.** Android gives the app no location in the background, and the app asks for
  none. For a car, set Settings → Listening → **Screen** to **Always on**.
- **Precise location only.** Approximate location is too coarse and too slow to tell sites apart. With approximate
  access the status reads "Roaming needs precise location" with **Open app settings**. With no access it reads
  "Location permission is off" (**Open app settings**), and with location off "Location is off" (**Turn on
  location**).
- **Taking location away ends the app.** If you turn off DSD-neo's location permission, or change it from precise to
  approximate, in Android's settings while DSD-neo runs, Android closes DSD-neo and listening stops. Android does
  not reopen it.
- **Reopened while listening.** If Android reopens DSD-neo's screen while it was still listening in the background,
  roaming stays off for that session: "Start listening again to use GPS roaming". Stop and start listening to use it
  again.
- **A switch in progress is not saved.** If DSD-neo closes during a switch, the switch is lost. Opening DSD-neo
  again with roaming on does not start listening by itself.

### Places and Update from RadioReference

An import also keeps where the system is: the states and the counties of the sites you imported (for a
conventional list, of the repeaters you chose). RadioReference sends these as numbers. After a system loads,
the app asks RadioReference for the state names, using your signed-in account, and fills them in on the
saved systems; no other detail about you is sent. The place shows on the saved system's card on Listen
("Johnson, Iowa", "Iowa · 5 counties", "Iowa") and drives Listen's **Place** order and search. A system saved
before this, or one whose names have not arrived, shows no place on its card, and in **Place** order it falls
under a **No place** heading until they arrive.

**Update from RadioReference** brings an existing saved system up to date. It is in the card's **More** menu for
a system with RadioReference sites, in the site chooser when a site has no coordinates, and under Listen's
**Place** and **Nearest** order as a line such as "12 saved systems have no place yet", where it updates only
those systems. For each saved RadioReference site it re-reads the site's name, position and place, and the
frequencies RadioReference lists for it (which decide whether a frequency change keeps the site, see [Editing a
saved site](#editing-a-saved-site)), and it fills in missing place names. The new list replaces the one kept, so
a frequency RadioReference no longer lists no longer keeps the site. It changes nothing else: the frequency each
site tunes, files, keys, avoids and the order you added systems in stay as they are, and a name that was made
from the site (the "System — Site" form) follows a renamed site. It counts systems as Listen shows them: a
system with several sites is one, on however many receivers, so updating a 35-site system reads "Updating 1 of
1" and "Updated 1 system." A site RadioReference no longer lists, or now lists twice under one site ID, is left
alone; a system it did not answer for, or none of whose sites it could update, is counted as "could not be
reached". It needs your RadioReference account: signed out, it opens the account screen instead. **Cancel**
stops it and keeps what it had saved. A site whose edit ended its RadioReference identity (see [Editing a saved
site](#editing-a-saved-site)) no longer links to RadioReference, so the update skips it.

The site chooser's note for a site without coordinates reads "No coordinates. Use Update from RadioReference to
check for new location data."

A build without RadioReference support (no libcurl or Expat) hides every one of these: the card's menu item, the
"no place yet" line with its action, and the chooser's button. The chooser's note then reads just "No coordinates."

## Terminal UI

Open the menu overlay with `Enter`, then **Trunking -> Channels & groups -> Import from
RadioReference...**. The wizard asks for your username, password and — in a keyless build — your
application key, verifies the account once, and then offers the same search modes as the Qt screen.
Selecting a system opens one modal panel with the site list, the three option toggles, and a preview of
the plan that is recomputed on every keystroke.

A trunked system is imported one site at a time, and a statewide network is usually worth importing
several times over — once per county you want to be able to tune. So an import does not close the
wizard: it writes its files, applies them to the session, releases the site selection and stays on the
site list, with a status line naming what it just wrote. Picking another site and pressing `Enter`
again imports that one too, with no second fetch. `Esc` closes the wizard when you are done.

Each import also becomes a saved system, which `dsd-neo --systems` and the desktop window start, and the wizard says
`Saved as "<name>".` It is saved with the receiver that the session runs on, in a session from your list as it is saved
there and without what you changed while it ran; a session without a radio takes the one that `config.ini` names. An
import that cannot be saved as a system stays a file, and the wizard says why. So does every import before you have
[saved lists](config-system.md#your-saved-lists).

The RadioReference rows are hidden in a build without libcurl or expat.

### Imported Systems browser

Once you have imported one or more systems, **Trunking -> Channels & groups -> Imported RadioReference
systems...** lists them — one row per stored import, not one per file, with the group list and channel
map an import wrote folded back together by the file name they share. Several rows can name the same
system: one per site, which is the point.

Each row shows the system name, the site it covers, its protocol, and its start frequency (or
`<freq> scan` for a conventional multi-repeater list, or `-` when the system carries no saved
settings). A `*` in the left gutter marks a row the running session is decoding. The two text columns
are measured against your terminal on every open, so a wide one shows more and an 80-column one
truncates with `..` rather than losing the frequency. The site column is dropped entirely when nothing
in the directory records one.

The site cell is blank for a file imported before dsd-neo recorded sites; a **Refresh from
RadioReference** fills it in.

Selecting a system offers three actions:

- **Use this system** re-applies it to the running session — decode mode, trunking, the channel map and
  group list, and the starting frequency — exactly as the original import did, without fetching anything.
  It works offline. A system imported before this feature landed (or one a newer build wrote) has no saved
  settings; its row reads **Load these files**, which loads whichever CSVs exist and leaves the decode mode
  unchanged.
- **Refresh from RadioReference** re-fetches the system and rebuilds its files in place, refreshing both
  halves in turn — for the site that row was built from, not for the system as a whole. This needs your
  account, like an import.
- **Delete imported files** removes that import's CSVs and their sidecars from disk after a confirmation
  that names the system *and* the site, since several rows can share a system name.
  It also names the saved systems and scan lists that use them, in both programs: these stay, without the file. Files
  that a decryption profile or a session of the other program uses are not deleted. Start a service again once you have
  saved lists: one from before is not known to use them.
  An import the running session uses is not deleted: "This session uses `<system>`. Choose another system first, then
  delete it." It counts as used when either file is the group list or channel map in force, the group list a scan row's
  own stands in for, or one of any trunk-scan target or `-Y` row, on air or not; neither file goes then. The decoder
  decides and deletes, after what was asked of it before, so the message can take a moment, and comes when you open the
  menu again if you closed it; "Deleting `<system>` is pending" says that there is no answer yet, and nothing is deleted
  until then. When one of the files is not the one that was listed any more, all of them stay (an edit of the same
  length within one tick of the file system's clock is missed). A file given with a variable in its path
  (`-G '$LISTS/x.csv'`) is told by what the variable says now: one changed while the session runs is not followed. A
  saved config that references a deleted path will fail to load it on the next launch.
  A CSV that cannot be deleted keeps its sidecar, so the system stays in the browser and can be deleted again; the
  status line says which files are still there. The log has their paths.

"Use this system" is possible because each generated file's sidecar now records *how* the import was
applied — the protocol, the start frequency, and the trunking, scanning, simulcast and ESK answers — next
to the *where it came from* provenance a refresh already uses. Both actions check the session first, as the
wizard does, and post nothing when it cannot take them; the status line says why. **Use this system** is
checked for the stored system's own decode mode (see [Receiver requirements](#receiver-requirements)), a
running trunk scan, and a trunk scan waiting for the next start. **Load these files** leaves the decode mode
alone, so it is checked only for a running trunk scan and, when it loads a channel map, a trunk scan waiting
for the next start.

### Picking a CSV to import

**Trunking -> Channels & groups -> Import channel map CSV...** and **Import group list CSV...** now
open a chooser of the imports directory's files of that kind — RadioReference file names carry spaces and
are tedious to type — with a final **Enter a path...** row that falls back to typing a path. When the
imports directory holds no matching file, the path prompt opens directly, so nothing changes for a user
with no imports.

### Where the files go

The terminal UI and the desktop window write their files to an `imports` directory beside your config file. The window
lists what is there under **Settings -> Imported files**, whichever program put it there:

| Platform | Directory |
|---|---|
| Linux / macOS, `XDG_CONFIG_HOME` set | `$XDG_CONFIG_HOME/dsd-neo/imports/` |
| Linux / macOS, otherwise | `$HOME/.config/dsd-neo/imports/` |
| Windows | `%APPDATA%\dsd-neo\imports\` |

If none of those variables is set there is nowhere to write, and the import is blocked with a message
naming the variable for your platform.

The Android app keeps its files in its own storage. Before the two programs on a computer shared their lists, the
desktop window had a folder of its own. Its files were copied when the shared lists were made; the old folder is still
there and is not written any more:

| Platform | Directory |
|---|---|
| Linux, `XDG_DATA_HOME` set | `$XDG_DATA_HOME/dsd-neo/DSD-neo/imports/` |
| Linux, otherwise | `$HOME/.local/share/dsd-neo/DSD-neo/imports/` |
| macOS | `$HOME/Library/Application Support/dsd-neo/DSD-neo/imports/` |
| Windows | `%APPDATA%\dsd-neo\DSD-neo\imports\` |

Do not delete it by hand: a file that could not be copied is still used from there.

Files that an older version imported in the terminal become saved systems when the shared lists are made
([the first start after an update](config-system.md#the-first-start-after-an-update)). One that does not say how to
receive its system stays a file; import it again to save it as a system. The rest of this section is about the files
that an import in the terminal UI writes.

The names are derived from the system name and the site, and are deterministic — `<system> - <site>
group.csv` and `<system> - <site> chan.csv`. Re-importing the *same site of the same system* overwrites
in place, so any config that references the path stays valid; importing a *different* site writes a new
pair beside it, which is how one statewide system ends up stored once per county. A conventional import
of several repeaters is named `<N> repeaters` rather than for a place. An import that includes a site with no
RadioReference ID is never taken as a re-import of a file already there (another repeater with no ID would
record the same sites), so it gets a name of its own.

RadioReference can have nothing usable any more for one half of a site you imported before: an EDACS system with no
channel numbers now, for one. The file of the earlier import is then kept beside the new one, for the session as in the
browser, and the status line says so: "Imported `<system>`. Its earlier channel map is kept: RadioReference has no
usable one now." (or "talkgroup list"). That file is not changed; its sidecar takes over how the system is started. It
has to be of the same system, sites and protocol and still load, and a conventional list keeps none, since its channel
map is the list itself. A stored half that cannot be kept stays under its name, and the new import takes another one, so
that the browser does not load the two together. When RadioReference has neither half, nothing stored changes and the
session gets no file.

A sidecar has room for 2,047 characters of site IDs, which is 341 IDs of five digits. An import whose IDs do not fit is
refused. A channel map that records more than 341 sites, which shorter IDs leave room for, is refused a refresh rather
than rebuilt from part of them; a talkgroup list that does is refreshed.

The system name is cut to 40 bytes and the site to 24, so a long system name cannot squeeze the site
out of the name. Anything else already holding a candidate name — another system, or a file of your own
— pushes the import onto ` (2)`, ` (3)` and so on, up to ` (9999)` before it refuses; both halves of one
import always share a name. The same site again replaces its own files whatever their number, also when a lower one is
free by now. A file with no readable sidecar is treated as yours and is never
overwritten.

An import's files are put in place together. If one of them cannot be written, the others are put back as they were, so
a re-import that fails leaves the files you had, your edits included. A symbolic link in place of a stored file is not
replaced: the import says the files could not be written. Each sidecar goes in before its CSV, so a dsd-neo that is
killed in the middle of an import leaves every CSV listed, and importing again uses the same names.

Putting back touches only what the import itself wrote. A file that something else changed or replaced in that moment (an
editor, another program) is left as it is, and what the path held before stays beside it, under the same name with
`.bak.1` (or another number) or `.tmp.` and six characters at its end. The import then names both: "The import files could not
be written. `<file>` was not put back: what it held before is in `<kept file>`." Compare the two, keep the one you want
under the CSV's name, and delete the other. The sidecar goes with the file it describes: a CSV that something else
changed is yours from then on, in no list and never overwritten, and the stored file's sidecar stays beside it
(`<file>.rr.bak.1`); give it the name `<file>.rr` again when you keep the stored file. The log has the full paths; the
terminal UI shows it when it closes. A stored file that changes while an import is about to replace it stops the import
too: it stays, and the others are put back. A change is told by the file's size and time, so one of the same length
within one tick of the file system's clock is missed.

On a network folder a file can be replaced and the system still report a failure. When nothing shows which it was, an
import, a refresh and the app say that the file "may or may not have been replaced" and name what to look at.

A refresh rewrites a file **in place** and never renames it, so a site that RadioReference has since
renamed shows its new name in the browser while its file keeps the old one.

### What applying does, and what a save keeps

A finished import is applied to the running session immediately: decode mode, trunking, the channel map and
group list, and the starting frequency. To start it again, choose its saved system. It is **not** written to your
config file at once. A session that was started with `--config` saves into that file when it ends, the import too, as it
always did. Persisting it there means **Config -> Save Config** (in a session that was started from your list
**Save config as...**), which keeps everything the import applied:

| Setting the import applies | Kept by Config -> Save | Key |
|---|---|---|
| Decode mode | Yes | `[mode] decode` |
| Trunking on/off | Yes | `[trunking] enabled` |
| Channel map (`-C`) and group list (`-G`) paths | Yes | `[trunking] chan_csv` / `group_csv` |
| Simulcast QPSK demodulation | Yes | `[mode] demod` |
| Conventional scanning (`-Y`) | Yes | `[trunking] scanner` |
| P25 learned-candidate preference (`-^`) | Yes | `[trunking] p25_prefer_candidates` |
| EDACS extended addressing and ESK | Yes | `[mode] edacs_addressing` / `edacs_esk` |

The last three had no INI key before this feature landed, which meant a saved config for a
multi-repeater Conventional Networked system, or for an EDACS system with ESK, decoded differently on the
next launch. They persist now. `edacs_addressing` (older files: `edacs_ea`) and `edacs_esk` refine the EDACS
decode preset without changing it — they are applied after `[mode] decode`, which resets both — in the same
way `dmr_mono` refines the DMR one.

Limits worth knowing:

- Applying is asynchronous and its outcome is reported by a status message from the decoder, not by the
  wizard: the wizard's `Imported <site>.` means the files were written and the apply was sent. Before it writes
  anything, the wizard checks the session the way the decoder will, and the preview shows `Blocked:` with the
  reason: the receiver for the system's decode mode (see [Receiver requirements](#receiver-requirements)), a
  running trunk scan (it manages its own channel maps), and a trunk scan waiting for the next start beside the
  channel map or the `-Y` scanner the import would set. A refused import stays on the site list with the
  system still loaded, so once the session can take it (the trunk scan stopped, the DSP bandwidth set), `Enter`
  imports it. The decoder checks again when the apply arrives; only it can see a SoapySDR device's rate.
- An import that has nothing to write (a TETRA system with no talkgroup a TETRA group list can carry writes no
  group list, and TETRA has no channel map) is still sent to the session, and the wizard says
  `Imported <site>; no files to save.` Such an import has no row in the Imported Systems browser, so it cannot
  be re-applied offline: import it again from RadioReference.
- The decoder checks everything it can before it changes anything: the receiver (see
  [Receiver requirements](#receiver-requirements)), a trunk scan waiting for the next start, the width an AM
  or Analog mode needs, whether a running I/Q replay can run the mode, and each CSV file. A refused import
  changes nothing (the call, a running `-Y` scan, the mode and the files all stay, and Config -> Save writes
  what it would have before), and the status message gives the reason, for example
  `Failed: RR import -> TETRA needs 72 kHz DSP bandwidth; set it and import again`.
- Something can still fail after those checks. A mode change that fails (a replay that does not reopen at the
  new rate, say) keeps its own message, which names the reason, for example
  `Failed: P25 Phase 1 -> the replay did not start at the new rate (see log)`, and the import goes no further.
  A CSV file that cannot be loaded by then (deleted in the meantime) is reported as a partial apply that names
  what did take, for example `Failed: RR import -> channel map not loaded; mode and talkgroups applied`.
  The previous system's channel map is cleared then, not kept: its rows would send the new system's calls to the
  old system's frequencies.
- The tune to the system's frequency reports how it went. A tune that fails is a partial apply
  (`Failed: RR import -> tune to 851.012500 MHz failed; mode applied`). A tuner that is busy (for example
  while auto-PPM trains) takes nothing: the rest applies and the message asks for a retry
  (`Deferred; retry: RR import -> tune to 851.012500 MHz deferred (tuner busy); mode applied`); a manual tune
  still waiting to land keeps the receiver. A tune that is still on its way says so at the end of the import's
  message (`...; tuning to 851.012500 MHz`), and when it ends the message changes: `...; tuned to 851.012500
  MHz`, the failure (with what else the import applied), or `Interrupted: RR import -> tune to 851.012500 MHz; a
  newer tune took over` (or `; the radio input stopped`). A failure is always shown; a landing or an
  interruption only replaces the import's own message while it is still shown, never a newer one. When trunking
  or the scanner takes the receiver on from there (a control-channel hunt, a grant, a scan step, or the P25
  Return-to-CC and Candidate cycle actions), nothing more is said. A session with no tuner (a WAV file, UDP
  audio) says nothing about a tune.
- An import on an I/Q replay never tunes, even with a rigctl radio connected: the capture decides the
  frequency.
- `-Y` scanning needs a live radio input (RTL-SDR, rtl_tcp, SoapySDR or Airspy) or a rigctl-controlled radio.
  On a WAV, UDP or TCP source, or an I/Q replay, the scanner never steps and the session will look stuck on the
  first frequency. The generator emits that warning and the panel shows it.

#### Receiver requirements

AM needs an I/Q radio input. TETRA needs a receiver that can decode it; when the session has none, the import
is refused with the reason:

| Input | TETRA import |
|---|---|
| RTL-SDR, rtl_tcp, SoapySDR or Airspy at a 72 kHz DSP bandwidth | Accepted |
| RTL-SDR, rtl_tcp, SoapySDR or Airspy at any other DSP bandwidth | Refused: set the DSP bandwidth to 72 kHz (or start with `-fT`), then import again. The import does not change it itself, because reopening the radio would restart an `--iq-capture` from the beginning |
| I/Q replay | Accepted; the replay is re-planned to a TETRA rate, or the import is refused when the capture cannot be resampled to one |
| Symbol capture (`.bin`, `.raw`, `.sym`) | Accepted |
| PulseAudio, WAV, TCP/UDP audio, stdin | Refused: TETRA needs an I/Q radio input or a symbol capture |
| A session started with `--tetra-uplink` | Refused: restart without `--tetra-uplink` |

In the Android and Qt app, a saved TETRA system is checked when it starts, as an AM one is. It starts on a USB
RTL-SDR, rtl_tcp or Airspy radio whose bandwidth is 72 kHz or App default (App default runs TETRA at 72 kHz,
whatever the default bandwidth in Settings). At any other bandwidth it is refused with the reason, because it would
start and never decode. A bandwidth the radio does not offer counts as the bandwidth it runs at: 48 kHz on a USB or
rtl_tcp radio, and on an Airspy the nearest bandwidth it offers (48 kHz for one above 72).

The add-system wizard checks the same thing before it saves: TETRA at a bandwidth other than 72 kHz cannot continue
until you choose 72 kHz or App default, or pick another decode mode, and the reason shows under the decode chips. The
wizard shows the bandwidth choice on an Airspy too, so that fix is always in reach. The note under App default shows
what it runs at (72 for TETRA). The import screen says what a TETRA system needs in its preview and again in the
review, including that some systems RadioReference lists as TETRA actually run Tetrapol, which dsd-neo cannot decode.
The terminal wizard says the same in three lines under the site list of a TETRA system: an I/Q radio at a TETRA rate (a
72 kHz DSP bandwidth on an RTL-SDR, rtl_tcp, SoapySDR or Airspy) or a symbol capture, and the Tetrapol caveat.

## What gets generated

The import produces up to two files and a decode flag. Which of them depends on the system type
RadioReference reports, resolved through its own type/flavor/voice tables rather than a baked-in
list — RadioReference adds rows over time.

| System | Decode flag | Channel map |
|---|---|---|
| P25, standard | `-ft -^` | Yes — it is the control-channel hunt list, after a loss and at session start ([Startup control-channel hunt](cli.md#startup-control-channel-hunt)) |
| P25, simulcast (LSM) | `-mq -^` | Yes |
| DMR Connect Plus | `-fs` | Yes, LCN-keyed, with a `999,<cc>` seed row |
| DMR Capacity Plus / Hytera XPT | `-fs` | Yes, LSN-paired (`2n-1`, `2n`) |
| DMR Tier III | `-fs` | Yes, keyed by RadioReference's Ch ID, with `0,<cc>` seed rows ([Tier III channel maps](#dmr-tier-iii-channel-maps)) |
| NXDN 4800 / 9600 | `-fi` / `-fn` | When the site publishes channel numbers; it is then the control-channel hunt list, at session start and after a loss ([Startup control-channel hunt](cli.md#startup-control-channel-hunt)) |
| EDACS Standard / Networked / Narrowband | `-fh`, or `-fH` with ESK | Yes, strictly positional |
| EDACS Extended Addressing | `-fe`, or `-fE` with ESK | Yes, strictly positional |
| P25 / DMR / NXDN **Conventional Networked** | see below | Only with two or more repeaters, each row named |
| TETRA | `-fT`, with trunking on | Never — the decoder learns the cell's carriers from its control channel |
| Everything else (LTR, Motorola, OpenSky, iDEN, MPT-1327, SmarTrunk, EDACS SCAT, …) | — | Import is blocked with a message |

The talkgroup list keeps only IDs the system can carry. A talkgroup whose RadioReference ID is
missing, not a number or too large to be one is skipped, and so is a TETRA group above 16777215
(TETRA group IDs are 24 bits; 16777215 itself, the broadcast group, is kept, and so is 0). The
preview counts each kind of skipped row in its own warning, and its talkgroup count, encryption counts and
sample show only the talkgroups the list will hold. When no talkgroup is left, the import
writes no talkgroup list and the warnings say why.

`-^` rides with every P25 import on purpose. Supplying a channel map tells the decoder a user LCN
list exists, which otherwise disables its own learned control-channel candidates; `-^` puts the
learned ones first and leaves the imported list as the backstop.

Two things the preview will warn about rather than silently paper over:

- **The P25 channel map's first column is a placeholder.** RadioReference publishes a small
  sequential index per site, not the 16-bit `(iden << 12) | chan` identifier the decoder looks up,
  so the map's *frequency ordering* is what makes it useful (it is the hunt rotation, including when a session starts on a
  quiet control channel) while the
  channel numbers themselves are inert. They are purged within seconds of control-channel lock,
  when the site's first `IDEN_UP` invalidates that band's slots.
- **Custom band plans are not carried.** When RadioReference publishes one for a P25 system the preview says
  so.
  The decoder takes a band plan as a P25 band plan CSV (`--p25-bandplan`, the Imports library's
  **P25 band plan** kind, or the terminal's **Import P25 band plan CSV...**; format in
  `docs/csv-formats.md`), which is one row per identifier rather than one per channel. Generating
  that file from the RadioReference plan is a follow-up: RadioReference publishes base, spacing and
  offset per entry but no identifier number or channel type.

## DMR Tier III channel maps

A Tier III map row is keyed by the frequency's RadioReference **Ch ID**, the channel number (1-4094, decimal) a grant
names. RadioReference's LCN column on a Tier III site is only the row's position in the listing, so a frequency with
no Ch ID, or one that is not a number, is left out, and the preview counts them:
`RadioReference lists no channel number for 3 frequencies; add them in the app.`

The rows of the primary control frequencies RadioReference marks come first; when none has a Ch ID, the primary's
key-`0` row takes that place instead, so a cold hunt reaches the known primary before any alternate. Then come the
alternates' rows, then the key-`0` rows of the marked control frequencies no row holds and not written yet, then the
other rows in channel order:

```csv
ChannelNumber(dec),frequency(Hz) (generated from RadioReference; do not delete this line)
0,451112500,default cc
5,451012500
7,451312500
```

Channel `0` is the null channel in Tier III, which no grant ever names, so this row puts the control frequency at the
front of the control-channel hunt list and nothing else. A file made only of such rows still loads: on a site that
sends its channels' frequencies over the air, that is all the decoder needs. That is also why the preview, when it
generates no map at all for a Tier III site, says the system needs one only "unless the site sends frequencies".

- **Ch ID can count timeslots.** On some Tier III sites RadioReference's Ch ID is per slot, `2 x channel + slot`,
  rather than the channel number the site announces. If the channels in the decoder's grants are about half of the
  Ch IDs, convert each one to `floor((N - 1) / 2)`: Ch IDs `603` and `604` are both channel `301`.
- **Files generated before this change keep their `999,<cc>,default cc` row** until you refresh them
  ([Refreshing](#refreshing)). On Tier III, 999 is a real channel number, so a grant to channel 999 would tune the
  control channel; the refresh writes the seed under `0` instead.

Connect Plus is unchanged: its 4-bit channel numbers never reach 999, so its map keeps the `999,<cc>` seed row.

## Conventional Networked systems

This flavor behaves unlike every other supported system and the UI treats it differently.

There is no trunking and no control channel. One RadioReference "site" is **one repeater on one
frequency**, so the unit of choice is the repeater, not the site — the picker becomes a
multi-select list, sorted by name, showing each repeater's frequency and colour code.

- **Two or more repeaters** produce a scanner frequency list (`-C`) and add `-Y`, which walks it
  after `trunk_hangtime` elapses with no sync. Each row's third column is that repeater's
  RadioReference site description, sanitised and capped the same way a talkgroup name is (collapsed
  whitespace, commas rewritten to `/`, control bytes dropped, 49 bytes) — this is what lets the
  scan mode display and call history show which repeater is being heard. A name that sanitises away
  to nothing is left off the row entirely rather than written empty, and shortening any name adds a
  warning to the preview.
- **Exactly one repeater** produces no file at all. The session simply tunes that frequency. This
  is deliberate: a one-entry scan list makes the scanner retune to the frequency it is already on
  at every hangtime expiry.
- Duplicate frequencies are dropped, with a warning: two repeaters can share one output.
- **Scanning needs a live radio input (RTL-SDR, rtl_tcp, SoapySDR or Airspy) or a rigctl-controlled
  radio.** On a WAV, UDP or TCP source, or an I/Q replay, the scanner never steps, so the session looks stuck
  on one frequency. The preview says so.

The repeater's **colour code is shown but never written to a file**. `dsd_opts` has no colour-code
field, because DMR reads it off the air; it is in the list only to help you recognise a repeater.

## TETRA systems

A TETRA import sets `-fT` with trunking on and writes at most one file, the talkgroup list. RadioReference's
decimal talkgroup ID is the group's TETRA ID, so the list works as it is. There is no channel map: every carrier of
a TETRA cell says where the cell's control channel is, so the decoder learns that from the air. Many TETRA systems
on RadioReference list no talkgroups at all; such an import writes no file (see
[What applying does](#what-applying-does-and-what-a-save-keeps)).

- **The start frequency.** As for every trunked system, the session starts on the frequency RadioReference marks
  as the site's control channel, else on the first frequency it lists, with a warning. Many TETRA sites mark none.
  The start frequency should be one the cell sends on (its downlink). RadioReference does not always list that:
  some systems list the frequencies the radios send on (the uplink), some list rounded values, and some list
  carrier numbers instead of frequencies. dsd-neo skips a value that is not a frequency it can tune, but it does
  not correct the others: check the frequency against the system's own listing.
- **Moving to the main carrier.** Calls are set up on the cell's main carrier. A session that starts on another
  carrier of the same cell moves to the main carrier by itself, once it has decoded a block there whose CRC
  passed. That needs a radio dsd-neo can tune (an I/Q replay stays where it is), and it only works from a carrier
  dsd-neo can already decode. dsd-neo does not search for a control channel: a start frequency that is silent,
  an uplink, or another system's stays where it is, and so does a session whose main carrier it cannot receive.
  Tune the cell's downlink yourself (in the app, edit the saved system's frequency), or pick another site. The
  TETRA entry under "Modes & Decoders" in `docs/cli.md` gives the details and the log lines.
- **The receiver.** See [Receiver requirements](#receiver-requirements). Any radio input decodes TETRA at a 72 kHz
  DSP bandwidth, an Airspy included.
- **Tetrapol.** Some systems RadioReference lists as TETRA actually run Tetrapol, which dsd-neo cannot decode.
  Nothing in RadioReference's data tells the two apart, so such a system imports like any other and then decodes
  nothing.
- **Trunk scan.** TETRA is not a `--trunk-scan` target type; follow one site at a time.

## Refreshing

A generated file remembers where it came from — the system ID, the selected sites, and which kind of
file it is. `Imported files → (tap a row) → Refresh from RadioReference` re-fetches the system and
replaces that file in place, keeping its stored path so every saved system referencing it stays
valid.

In the terminal UI refresh lives inside the **Imported Systems** browser (above): pick a system, then
**Refresh from RadioReference**. Provenance travels in a plain-text sidecar written next to each generated
file (`<file>.rr`) recording the system ID, the selected sites, the partial-encryption answer and — new
with the Imported Systems browser — the re-apply recipe. A file with no sidecar is not a managed import, so
it is left out of the browser rather than offered and refused; when nothing in the directory has one, the
browser reports that no imports were found there.

- The staging copy is validated **before** the stored copy is touched, so a fault page or a
  truncated response cannot destroy working local data.
- A channel map's sites are matched by RadioReference `siteId`, not by position and not by RF site
  number: the site list is free to be reordered, and a system can number several sites the same. In the
  app (Qt and Android), a talkgroup list is rebuilt from the system and its recorded listening policy
  alone, since talkgroups are the system's: it still refreshes after every site it was first imported
  with has gone from RadioReference. The terminal UI still needs one of those sites listed, among the first
  341 the sidecar records, and refuses a list whose sidecar records none.
- A site ID that RadioReference now lists for more than one site cannot say which of them a file was built
  from. A channel-map refresh is then refused before anything is replaced or reloaded: "RadioReference now lists
  more than one site with this file's id, so it was not refreshed." A talkgroup list still refreshes and reloads;
  in the terminal UI its sidecar keeps the site label it had rather than taking either site's name.
- A file that changes while its refresh is fetching (an edit by hand, **Update from file** in the app, a
  removal and a new file under the same name, or the running session saving a talkgroup change into it)
  is left as it is: "The file changed while it was refreshing, so it was left as it is." Refresh it again
  to take RadioReference's copy.
- A file that is missing or cannot be read is not refreshed, and nothing is fetched: "This file could
  not be read, so it was not refreshed. Check that it is still there and try again." In the app, the library row
  and what references it stay as they are, since the problem may pass.
- A refreshed file is pushed into a running session only when that session is actually using it.
  The terminal and the app send the session a reload naming the refreshed file, and the decoder
  decides when it applies it: it reloads the file only if it is the channel map or group list in use
  at that moment, so a session that moved to another file, or a `-Y` row's own list, is left alone.
  Applying a channel map replaces the live one wholesale and discards what the decoder had learned
  on the air — see `docs/csv-formats.md`.
- A talkgroup-list refresh in which none of RadioReference's talkgroups has a usable ID keeps the
  stored list and says so, rather than replacing it with an empty one.
- The "treat partly encrypted as encrypted" answer is recorded with the file, so a refresh
  regenerates the talkgroup list with the answer the original import was given rather than the
  UI default.

## Terms of service

Sourced from RadioReference's
[Database Web Service API article](https://support.radioreference.com/hc/en-us/articles/18844460198932-Database-Web-Service-API):

- Each end user authenticates with **their own credentials** and must hold **their own active
  premium subscription**. Credentials are never shared or pooled.
- The application key is issued **per application**.
- The API may not be used to reproduce, mirror, or substitute for the RadioReference.com website.
  Non-radio-programming uses require a separate commercial licence.

RadioReference publishes no rate limit. dsd-neo is conservative by construction: one worker thread
per client, so a client has at most one request in flight at a time.

### Use my location (Android)

In **Find a system**, **Use my location** requests approximate foreground location.
Granting coarse location permission is optional; ZIP, Browse and system ID searches
remain available after denial. After permission is granted, location acquisition and
reverse geocoding each have a separate 20-second timeout. Lookup can reuse the newest
usable cached fix from an enabled provider if it is at most ten minutes old and its reported
accuracy is within 10 km. Cache age uses Android's monotonic clock; the original fix
timestamp is retained. This avoids waiting for a fresh update when Android throttles
approximate location. Android 12+ tries both the platform fused and network providers
when no usable cached fix exists; older versions use the network provider.
A successful US five-digit postal code enters the existing ZIP
lookup. Other countries, missing postal codes and geocoding errors direct you to Browse.
Desktop hosts hide this button by default.

A newer search or Browse request cancels the pending location lookup; late results
cannot replace the newer results. Android Activity teardown also cancels it. A valid
fix is retained privately (latitude, longitude, accuracy in metres and timestamp in
milliseconds), even if geocoding fails, for later nearby-site selection. It expires
after 24 hours using the existing preference expiry timer and load/read checks.
Coordinates are not added to diagnostics or exports.

Nearby lookup and the site chooser share one location request owner. Leaving
RadioReference cancels its pending lookup; asking for location in either screen
retires the previous caller, and late replies cannot replace the current request.

### Android encryption review

New Qt/Android imports default to keeping encrypted and partly encrypted talkgroups
enabled. The review can instead exclude fully encrypted groups, or fully and partly
encrypted groups. Exclusion disables the entire group, including its clear calls;
installing keys does not override that listening policy. Refresh retains the policy
stored with each import, including legacy exclusion choices. The terminal wizard
and legacy generation API retain their previous default behavior.

Country/state/county and site/repeater pickers support search. Selection is retained
while filtering, and the final review lists sites, modulation, source requirements,
policy and generated files (or that there are none) before import. Cancelling a
request keeps earlier search results available. Location denial leaves ZIP, Browse
and direct system ID usable.
