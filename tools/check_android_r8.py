#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check the shipped DEX/JNI boundary and R8 metadata, without an Android device."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
# Only SDK dexdump output is parsed; dex_api rejects DTD/entity declarations.
import xml.etree.ElementTree as ET  # nosemgrep: python.lang.security.use-defused-xml.use-defused-xml
import zipfile


ROOT = Path(__file__).resolve().parents[1]
R8_METADATA = "BUNDLE-METADATA/com.android.tools/r8.json"
R8_MAPPING = "BUNDLE-METADATA/com.android.tools.build.obfuscation/proguard.map"
APP_PACKAGE = "io/github/arancormonk/dsdneo/"
QT_PACKAGE = "org/qtproject/qt/android/"
# Qt 6.11.2 upcalls that include unannotated constructors and teardown/loader
# methods. The annotation/native-method rules cover the wider Qt JNI surface.
QT_CALLS = (
    ("QtNative", "activity", "()Landroid/app/Activity;", True),
    ("QtNative", "service", "()Landroid/app/Service;", True),
    ("QtNative", "getContext", "()Landroid/content/Context;", True),
    ("QtNative", "getQtThread", "()Lorg/qtproject/qt/android/QtThread;", True),
    ("QtNative", "setStarted", "(Z)V", True),
    ("QtThread", "exit", "()V", False),
    ("QtLoader", "isUncompressedNativeLibs", "()Z", True),
    ("QtWindow", "<init>", "(Landroid/content/Context;ZLorg/qtproject/qt/android/QtWindow;"
     "Lorg/qtproject/qt/android/QtInputConnection$QtInputConnectionListener;)V", False),
    ("QtWindow", "setParent", "(Lorg/qtproject/qt/android/QtWindow;)V", False),
    ("QtClipboardManager", "<init>", "(Landroid/content/Context;J)V", False),
    ("QtView", "createWindow", "(J)V", False),
    ("extras/QtAndroidBinder", "<init>", "(J)V", False),
    ("extras/QtAndroidBinder", "setId", "(J)V", False),
    ("extras/QtAndroidServiceConnection", "<init>", "(J)V", False),
    ("extras/QtAndroidServiceConnection", "setId", "(J)V", False),
)
# Unannotated instance fields read by Qt's native APK file engine. This path is
# exercised by Play's uncompressed native libraries, unlike the sideload APK.
# Then the Qt fields the app itself reads by name.
QT_FIELDS = (
    ("QtApkFileEngine$JFileInfo", "relativePath", "Ljava/lang/String;", False),
    ("QtApkFileEngine$JFileInfo", "size", "J", False),
    ("QtApkFileEngine$JFileInfo", "isDir", "Z", False),
    # Read by name from Kotlin (QtCursorHandle.kt) to hide the text cursor handle before an autofill request.
    ("QtEditText", "m_cursorHandle", "Lorg/qtproject/qt/android/CursorHandle;", False),
    ("CursorHandle", "m_popup", "Landroid/widget/PopupWindow;", False),
)


def descriptor(java_type):
    primitives = {
        "void": "V", "boolean": "Z", "byte": "B", "char": "C", "short": "S",
        "int": "I", "long": "J", "float": "F", "double": "D",
    }
    if java_type.endswith("[]"):
        return "[" + descriptor(java_type[:-2])
    return primitives.get(java_type, "L" + java_type.replace(".", "/") + ";")


def dex_api(xml):
    """Use SDK dexdump's definitions, not string/method references in the DEX."""
    if "<!DOCTYPE" in xml or "<!ENTITY" in xml:
        raise ValueError("Unexpected DTD/entity declaration in dexdump output")
    classes, methods, fields = set(), {}, {}
    for package in ET.fromstring(xml).findall("package"):
        for cls in package.findall("class"):
            owner = (package.attrib["name"] + "." + cls.attrib["name"]).strip(".").replace(".", "/")
            classes.add(owner)
            for field in cls.findall("field"):
                key = (owner, field.attrib["name"], descriptor(field.attrib["type"]))
                fields[key] = field.attrib
            for method in cls.findall("method") + cls.findall("constructor"):
                args = "".join(descriptor(p.attrib["type"]) for p in method.findall("parameter"))
                signature = "(" + args + ")" + descriptor(method.get("return", "void"))
                name = method.attrib["name"]
                if method.tag == "constructor":
                    name = "<clinit>" if method.get("static") == "true" else "<init>"
                methods[(owner, name, signature)] = method.attrib
    return classes, methods, fields


def jni_contract(source_root):
    """Read literal QJniObject upcalls and exported downcalls from production C++.

    Upcalls into Qt's own package count too: the app calls Qt's registered density native by name (display size).
    read_static_counter(owner, "name") is a checked static ()J call (GPS roaming's counters, #786): it counts as that
    upcall.
    """
    upcalls, downcalls = set(), set()
    call = re.compile(
        r'QJniObject::callStatic(?:ObjectMethod|Method(?:<[^>]+>)?)\s*\(\s*'
        r'(\w+|"[^"\n]+")\s*,\s*"([^"\n]+)"\s*,\s*"([^"\n]+)"'
    )
    counter = re.compile(r'\bread_static_counter\s*\(\s*(\w+|"[^"\n]+")\s*,\s*"([^"\n]+)"\s*\)')
    counter_definition = re.compile(r'\bread_static_counter\s*\(\s*const\b')
    for path in (source_root / "android").glob("*.cpp"):
        source = re.sub(r'/\*.*?\*/|//[^\n]*', '', path.read_text(), flags=re.S)
        aliases = dict(re.findall(r'const char\*\s+(\w+)\s*=\s*"([^"\n]+)"', source))
        calls = list(call.finditer(source))
        if len(calls) != source.count("QJniObject::callStatic"):
            raise ValueError(f"Unrecognized JNI call syntax in {path}; extend the artifact check")
        counters = list(counter.finditer(source))
        uses = len(re.findall(r'\bread_static_counter\s*\(', source)) - len(counter_definition.findall(source))
        if len(counters) != uses:
            raise ValueError(f"Unrecognized read_static_counter() call in {path}; extend the artifact check")
        found = [match.groups() for match in calls]
        found += [(owner, name, "()J") for owner, name in (match.groups() for match in counters)]
        for owner, name, signature in found:
            owner = owner.strip('"') if owner.startswith('"') else aliases[owner]
            if owner.startswith(APP_PACKAGE) or owner.startswith(QT_PACKAGE):
                upcalls.add((owner, name, signature))
        for name in re.findall(r'Java_io_github_arancormonk_dsdneo_DsdNative_(\w+)\s*\(', source):
            downcalls.add((APP_PACKAGE + "DsdNative", name))
    if not upcalls or not downcalls:
        raise ValueError("No app JNI contract found")
    return upcalls, downcalls


# What each JNI C type of an exported native can be in a Java descriptor.
JNI_TYPES = {
    "void": "V", "jboolean": "Z", "jint": "I", "jlong": "J", "jfloat": "F", "jdouble": "D",
    "jstring": "Ljava/lang/String;", "jbyteArray": r"\[B", "jintArray": r"\[I", "jlongArray": r"\[J",
    "jobject": "L[^;]+;",
    # Every array of objects the app passes is one of strings; the C++ side casts each element to jstring.
    "jobjectArray": r"\[Ljava/lang/String;",
}


def native_signatures(source_root):
    """A pattern for the Java descriptor of each exported DsdNative native, from its C++ definition.

    JNI finds an exported native by name alone, so a Kotlin declaration whose types differ still links and then reads
    its arguments wrong.
    """
    definition = re.compile(
        r'JNIEXPORT\s+(\w+)\s+JNICALL\s+Java_io_github_arancormonk_dsdneo_DsdNative_(\w+)\s*\(([^)]*)\)\s*\{')
    signatures = {}
    for path in (source_root / "android").glob("*.cpp"):
        source = re.sub(r'/\*.*?\*/|//[^\n]*', '', path.read_text(), flags=re.S)
        for result, name, parameters in definition.findall(source):
            types = [parameter.split()[0] for parameter in parameters.split(",")][2:]
            unknown = [java for java in (*types, result) if java not in JNI_TYPES]
            if unknown:
                raise ValueError(f"Unrecognized JNI type {unknown[0]} in {name}; extend the artifact check")
            signatures[(APP_PACKAGE + "DsdNative", name)] = (
                r"\(" + "".join(JNI_TYPES[java] for java in types) + r"\)" + JNI_TYPES[result])
    return signatures


def verify_jni(classes, methods, fields, upcalls, downcalls, qt_classes,
               qt_calls=QT_CALLS, qt_fields=QT_FIELDS, signatures=None):
    errors = []
    for (owner, name, signature), attrs in methods.items():
        wanted = (signatures or {}).get((owner, name))
        if wanted and attrs.get("native") == "true" and not re.fullmatch(wanted, signature):
            errors.append(f"Native JNI binding does not match its C++ definition: {(owner, name, signature)}")
    for key in sorted(upcalls):
        if key not in methods or methods[key].get("static") != "true":
            errors.append(f"Missing static JNI entry point: {key}")
    native_methods = {(owner, name) for (owner, name, _), attrs in methods.items()
                      if attrs.get("native") == "true"}
    for key in sorted(downcalls - native_methods):
        errors.append(f"Missing native JNI binding: {key}")
    for owner in sorted(qt_classes - classes):
        errors.append(f"Missing Qt class referenced by a native library: {owner}")
    for owner, name, signature, static in qt_calls:
        key = (QT_PACKAGE + owner, name, signature)
        if key not in methods or methods[key].get("static") != str(static).lower():
            errors.append(f"Missing Qt JNI entry point: {key}")
    for owner, name, signature, static in qt_fields:
        key = (QT_PACKAGE + owner, name, signature)
        if key not in fields or fields[key].get("static") != str(static).lower():
            errors.append(f"Missing Qt JNI field: {key}")
    if errors:
        raise ValueError("\n".join(errors))


def verify_mapping(mapping):
    if "# compiler: R8" not in mapping or not re.search(r"(?m)^\S+ -> \S+:$", mapping):
        raise ValueError("Missing or empty R8 mapping (retain the mapping from this exact build)")


def verify_metadata(metadata):
    if not isinstance(metadata, dict):
        raise ValueError("Invalid R8 bundle metadata")
    options = metadata.get("options", {})
    if not isinstance(options, dict):
        raise ValueError("Invalid R8 options metadata")
    for option in ("isObfuscationEnabled", "isOptimizationsEnabled", "isShrinkingEnabled"):
        if options.get(option) is not True:
            raise ValueError(f"R8 bundle metadata does not enable {option}")
    resources = metadata.get("resourceOptimization", {})
    if not isinstance(resources, dict) or resources.get("isOptimizedShrinkingEnabled") is not True:
        raise ValueError("R8 resource shrinking is disabled")


def inspect_artifact(artifact, dexdump, source_root, mapping_path=None):
    classes, methods, fields, qt_classes = set(), {}, {}, set()
    dex_bytes = 0
    with zipfile.ZipFile(artifact) as archive, tempfile.TemporaryDirectory(prefix="dsd-r8-") as temp:
        entries = archive.namelist()
        dex_names = [name for name in entries if re.search(r"(?:^|/)classes\d*\.dex$", name)]
        if not dex_names:
            raise ValueError("Artifact contains no DEX files")
        for index, name in enumerate(dex_names):
            data = archive.read(name)
            dex_bytes += len(data)
            if b"~~R8{" not in data:
                raise ValueError(f"{name} has no R8 compiler marker")
            path = Path(temp) / f"classes{index}.dex"
            path.write_bytes(data)
            result = subprocess.run([str(dexdump), "-l", "xml", str(path)],
                                    check=True, capture_output=True, text=True)
            found_classes, found_methods, found_fields = dex_api(result.stdout)
            classes.update(found_classes)
            methods.update(found_methods)
            fields.update(found_fields)
        for name in entries:
            if name.endswith(".so"):
                qt_classes.update(s.decode("ascii") for s in re.findall(
                    rb"org/qtproject/qt/android/[\w/$]+", archive.read(name)))
        if not qt_classes:
            raise ValueError("Artifact contains no Qt native JNI references")
        metadata = None
        if "base/manifest/AndroidManifest.xml" in entries:
            metadata = json.loads(archive.read(R8_METADATA))
            verify_metadata(metadata)
            verify_mapping(archive.read(R8_MAPPING).decode("utf-8"))
        elif mapping_path is None:
            raise ValueError("APK validation needs --mapping from the same build")
        if mapping_path is not None:
            verify_mapping(mapping_path.read_text())
    upcalls, downcalls = jni_contract(source_root)
    verify_jni(classes, methods, fields, upcalls, downcalls, qt_classes,
               signatures=native_signatures(source_root))
    print(f"R8 OK: {len(upcalls)} app upcalls, {len(downcalls)} native bindings, "
          f"{len(QT_CALLS)} Qt upcalls, {len(QT_FIELDS)} Qt JNI fields, {len(qt_classes)} Qt JNI classes; "
          f"{dex_bytes:,} uncompressed DEX bytes "
          f"({dex_bytes / 1048576:.2f} MiB)")
    if metadata is not None:
        print("R8 bundle metadata: optimization, obfuscation, code/resource shrinking enabled; "
              "stats=" + json.dumps(metadata.get("stats", {}), sort_keys=True))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("artifact", type=Path, help="Release APK or AAB")
    parser.add_argument("--dexdump", type=Path, required=True, help="SDK build-tools dexdump")
    parser.add_argument("--mapping", type=Path, help="APK build/outputs/mapping/release/mapping.txt")
    parser.add_argument("--source-root", type=Path, default=ROOT)
    args = parser.parse_args()
    try:
        inspect_artifact(args.artifact, args.dexdump, args.source_root, args.mapping)
    except (ValueError, KeyError, OSError, zipfile.BadZipFile, ET.ParseError,
            subprocess.CalledProcessError) as error:
        parser.exit(1, f"R8 verification failed: {error}\n")


if __name__ == "__main__":
    main()
