#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate OSV commit input or add pinned PFFFT provenance to an SPDX SBOM."""

import argparse
import json
from pathlib import Path
import re

PINS = Path(__file__).resolve().with_name("ci-dependency-pins.env")
REPO = "https://github.com/arancormonk/pffft-neo"
PACKAGE_ID = "SPDXRef-Package-dsd-pffft"
# The copy mbe-neo embeds (MBELIB_PFFFT_SHA). Desktop packages ship the shared mbe-neo, which keeps its copy private, so
# its revision ships beside dsd-neo's when the two pins differ. Android links mbe-neo statically and dsd-neo's copy
# serves both callers (CMakeLists.txt, dsd-neo_mbe_link), so only dsd-neo's revision ships there.
MBE_PACKAGE_ID = "SPDXRef-Package-mbe-neo-pffft"
# pffft-neo's declared license; the LicenseRef text is its retained-notice record, tracked in LICENSES/.
LICENSE_DECLARED = "GPL-2.0-or-later AND LicenseRef-PFFFT"
LICENSEREF = PINS.parents[1] / "LICENSES" / "LicenseRef-PFFFT.txt"


def read_pins(path=PINS, mbe=False):
    """dsd-neo's PFFFT pins, and with @p mbe the pins of the copy mbe-neo embeds."""
    text = path.read_text(encoding="utf-8")
    result = {}
    names = [("PFFFT_SHA", 40), ("PFFFT_ARCHIVE_SHA256", 64)]
    if mbe:
        names += [("MBELIB_PFFFT_SHA", 40), ("MBELIB_PFFFT_TARBALL_SHA512", 128)]
    for name, size in names:
        values = re.findall(rf"^{name}=(.*)$", text, re.MULTILINE)
        if len(values) != 1 or not re.fullmatch(rf"[0-9a-f]{{{size}}}", values[0]):
            raise ValueError(f"Expected one valid {name} in {path}")
        result[name] = values[0]
    return result


def shipped_revisions(pins, platform=None):
    """The pffft-neo commits a package of @p platform ships: dsd-neo's, and on desktop platforms mbe-neo's own copy when
    it is another revision."""
    revisions = [pins["PFFFT_SHA"]]
    if platform != "android" and pins["MBELIB_PFFFT_SHA"] != pins["PFFFT_SHA"]:
        revisions.append(pins["MBELIB_PFFFT_SHA"])
    return revisions


def package_record(ident, sha, source, checksum):
    return {
        "name": "pffft-neo", "SPDXID": ident, "versionInfo": sha,
        "downloadLocation": f"{REPO}/archive/{sha}.tar.gz",
        "homepage": REPO, "filesAnalyzed": False,
        "licenseConcluded": "NOASSERTION", "licenseDeclared": LICENSE_DECLARED,
        "copyrightText": "NOASSERTION",
        "sourceInfo": f"{source} from {REPO} at commit {sha}",
        "checksums": [checksum],
        "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                          "referenceLocator": f"pkg:github/arancormonk/pffft-neo@{sha}"}],
    }


def add_spdx(document, pins, platform=None):
    sha = pins["PFFFT_SHA"]
    records = [package_record(PACKAGE_ID, sha, "Compiled into dsd-neo",
                              {"algorithm": "SHA256", "checksumValue": pins["PFFFT_ARCHIVE_SHA256"]})]
    if len(shipped_revisions(pins, platform)) > 1:
        records.append(package_record(MBE_PACKAGE_ID, pins["MBELIB_PFFFT_SHA"], "Embedded in the shared mbe-neo library",
                                      {"algorithm": "SHA512", "checksumValue": pins["MBELIB_PFFFT_TARBALL_SHA512"]}))
    packages = document.setdefault("packages", [])
    if any(package.get("SPDXID") in (PACKAGE_ID, MBE_PACKAGE_ID) for package in packages):
        raise ValueError("SBOM already contains the pinned PFFFT package")
    for record in records:
        packages.append(record)
        document.setdefault("relationships", []).append({
            "spdxElementId": document["SPDXID"], "relationshipType": "DESCRIBES",
            "relatedSpdxElement": record["SPDXID"],
        })
    # SPDX needs the text of every LicenseRef a package names; legal_inventory.py reuses this record.
    text = LICENSEREF.read_text(encoding="utf-8")
    extracted = document.setdefault("hasExtractedLicensingInfos", [])
    known = [record for record in extracted if record.get("licenseId") == "LicenseRef-PFFFT"]
    if any(record.get("extractedText") != text for record in known):
        raise ValueError("SBOM already carries a different LicenseRef-PFFFT text")
    if not known:
        extracted.append({"licenseId": "LicenseRef-PFFFT", "extractedText": text, "name": "LicenseRef-PFFFT"})
    return document


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    action = parser.add_mutually_exclusive_group(required=True)
    action.add_argument("--osv", type=Path, help="write OSV custom lockfile")
    action.add_argument("--spdx", type=Path, help="enrich an SPDX JSON SBOM in place before attestation")
    parser.add_argument("--platform", choices=("linux", "macos", "windows", "android"),
                        help="the package's platform; android ships only dsd-neo's revision (default: desktop)")
    args = parser.parse_args()
    pins = read_pins(mbe=True)
    if args.osv:
        # Every revision any package ships.
        document = {"results": [{"packages": [{"package": {
            "name": "github.com/arancormonk/pffft-neo", "commit": sha,
        }} for sha in shipped_revisions(pins, args.platform)]}]}
        output = args.osv
    else:
        output = args.spdx
        document = add_spdx(json.loads(output.read_text(encoding="utf-8")), pins, args.platform)
    output.write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
