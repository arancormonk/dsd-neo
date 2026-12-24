#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Regressions for validation of the optimized Android artifacts."""

from pathlib import Path
import re
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
import check_android_r8 as r8


DEX_XML = """<api><package name="io.github.arancormonk.dsdneo">
<class name="DecoderService">
  <method name="startDecoder" return="int" static="true" native="false">
    <parameter type="android.content.Context"/><parameter type="java.lang.String[]"/><parameter type="long"/>
    <parameter type="long"/><parameter type="long"/>
  </method>
  <method name="lifecycleStatus" return="java.lang.String" static="true" native="false"/>
</class>
<class name="DsdNative">
  <method name="nativeRun" return="int" static="false" native="true"/>
</class>
</package><package name="org.qtproject.qt.android">
<class name="QtDisplayManager">
  <method name="handleScreenDensityChanged" return="void" static="true" native="true">
    <parameter type="double"/>
  </method>
</class>
<class name="QtWindow">
  <constructor name="QtWindow" static="false"><parameter type="long"/></constructor>
</class>
<class name="QtApkFileEngine$JFileInfo">
  <field name="relativePath" type="java.lang.String" static="false"/>
  <field name="size" type="long" static="false"/>
  <field name="isDir" type="boolean" static="false"/>
</class>
<class name="QtEditText">
  <field name="m_cursorHandle" type="org.qtproject.qt.android.CursorHandle" static="false"/>
</class>
<class name="CursorHandle">
  <field name="m_popup" type="android.widget.PopupWindow" static="false"/>
</class>
</package></api>"""


def kept_static_methods(class_name):
    """The (name, descriptor) of each `public static` method the app's ProGuard rules keep in `class_name`."""
    rules = (ROOT / "android/package/proguard-rules.pro").read_text(encoding="utf-8")
    block = re.search(r"-keep\S*\s+class\s+" + re.escape(r8.APP_PACKAGE.replace("/", ".") + class_name) +
                      r"\s*\{([^}]*)\}", rules)
    if not block:
        return set()
    kept = set()
    for result, name, parameters in re.findall(r"public static ([\w.\[\]]+) (\w+)\(([^)]*)\);", block.group(1)):
        args = "".join(r8.descriptor(p.strip()) for p in parameters.split(",") if p.strip())
        kept.add((name, "(" + args + ")" + r8.descriptor(result)))
    return kept


START = (r8.APP_PACKAGE + "DecoderService", "startDecoder",
         "(Landroid/content/Context;[Ljava/lang/String;JJJ)I")
NATIVE = (r8.APP_PACKAGE + "DsdNative", "nativeRun")
# The app hands Qt a new display density through Qt's own registered native (display size).
QT_DENSITY = (r8.QT_PACKAGE + "QtDisplayManager", "handleScreenDensityChanged", "(D)V")


class R8ArtifactTests(unittest.TestCase):
    def check_api(self, xml=DEX_XML, upcalls=None, downcalls=None, qt_classes=None, qt_calls=()):
        classes, methods, fields = r8.dex_api(xml)
        r8.verify_jni(classes, methods, fields, upcalls if upcalls is not None else {START},
                      downcalls if downcalls is not None else {NATIVE},
                      qt_classes or {r8.QT_PACKAGE + "QtWindow"}, qt_calls)

    def test_preserved_jni_contract(self):
        self.check_api(qt_calls=(("QtWindow", "<init>", "(J)V", False),))

    def test_removed_or_renamed_upcall_fails(self):
        with self.assertRaisesRegex(ValueError, "Missing static JNI entry point"):
            self.check_api(DEX_XML.replace('name="startDecoder"', 'name="a"'))

    def test_changed_signature_fails(self):
        with self.assertRaisesRegex(ValueError, "Missing static JNI entry point"):
            self.check_api(DEX_XML.replace("java.lang.String[]", "java.lang.Object[]"))

    def test_instance_method_cannot_replace_static_bridge(self):
        with self.assertRaisesRegex(ValueError, "Missing static JNI entry point"):
            self.check_api(DEX_XML.replace('static="true"', 'static="false"'))

    def test_native_binding_must_still_be_native(self):
        with self.assertRaisesRegex(ValueError, "Missing native JNI binding"):
            self.check_api(DEX_XML.replace('native="true"', 'native="false"'))

    def test_native_binding_class_name_must_survive(self):
        with self.assertRaisesRegex(ValueError, "Missing native JNI binding"):
            self.check_api(DEX_XML.replace('name="DsdNative"', 'name="a"'))

    def test_native_qt_class_cannot_disappear(self):
        with self.assertRaisesRegex(ValueError, "Missing Qt class"):
            self.check_api(qt_classes={r8.QT_PACKAGE + "QtServiceBase"})

    def test_app_upcall_into_qt_is_checked(self):
        self.check_api(upcalls={START, QT_DENSITY})
        for change, broken in (
                ("renamed method", DEX_XML.replace('name="handleScreenDensityChanged"', 'name="a"')),
                ("renamed class", DEX_XML.replace('name="QtDisplayManager"', 'name="a"')),
                ("other descriptor", DEX_XML.replace('<parameter type="double"/>', '<parameter type="float"/>')),
                ("not static", DEX_XML.replace('return="void" static="true" native="true"',
                                               'return="void" static="false" native="true"'))):
            with self.subTest(change=change):
                with self.assertRaisesRegex(ValueError, "Missing static JNI entry point"):
                    self.check_api(broken, upcalls={START, QT_DENSITY})

    def test_unannotated_qt_method_cannot_disappear(self):
        with self.assertRaisesRegex(ValueError, "Missing Qt JNI entry point"):
            self.check_api(qt_calls=(("QtWindow", "setParent", "(Lorg/qtproject/qt/android/QtWindow;)V", False),))

    def test_cursor_handle_fields_cannot_be_removed_or_renamed(self):
        for name in ("m_cursorHandle", "m_popup"):
            with self.subTest(field=name), self.assertRaisesRegex(ValueError, "Missing Qt JNI field"):
                self.check_api(DEX_XML.replace(f'name="{name}"', 'name="a"'))
        with self.assertRaisesRegex(ValueError, "Missing Qt JNI field"):
            self.check_api(DEX_XML.replace('type="org.qtproject.qt.android.CursorHandle"', 'type="org.qtproject.qt.android.c"'))

    def test_apk_file_info_field_cannot_be_removed_or_renamed(self):
        for name in ("relativePath", "size", "isDir"):
            with self.subTest(field=name), self.assertRaisesRegex(ValueError, "Missing Qt JNI field"):
                self.check_api(DEX_XML.replace(f'name="{name}"', 'name="a"'))
        for field in ('<field name="size" type="long" static="false"/>',
                      '<field name="isDir" type="boolean" static="false"/>'):
            with self.subTest(removed=field), self.assertRaisesRegex(ValueError, "Missing Qt JNI field"):
                self.check_api(DEX_XML.replace(field, ""))

    def test_apk_file_info_field_descriptor_and_staticness_must_match(self):
        for old, new in (('type="long"', 'type="int"'),
                         ('name="size" type="long" static="false"',
                          'name="size" type="long" static="true"')):
            with self.subTest(change=new), self.assertRaisesRegex(ValueError, "Missing Qt JNI field"):
                self.check_api(DEX_XML.replace(old, new))

    def test_arrays_and_primitive_descriptors(self):
        self.assertEqual(r8.descriptor("long[][]"), "[[J")
        self.assertEqual(r8.descriptor("org.qtproject.qt.android.QtInputConnection$QtInputConnectionListener"),
                         "Lorg/qtproject/qt/android/QtInputConnection$QtInputConnectionListener;")

    def test_dtd_and_entity_declarations_are_refused(self):
        for declaration in ('<!DOCTYPE api [<!ENTITY value "expanded">]>', '<!ENTITY value "expanded">'):
            with self.subTest(declaration=declaration), self.assertRaisesRegex(ValueError, "DTD/entity"):
                r8.dex_api(declaration + DEX_XML)

    def test_native_binding_types_must_match_the_definition(self):
        # The answer about the saved RadioReference password (#1160) and every other export, by its C++ definition.
        signatures = r8.native_signatures(ROOT)
        _, downcalls = r8.jni_contract(ROOT)
        self.assertEqual(downcalls, set(signatures))
        key = (r8.APP_PACKAGE + "DsdNative", "nativeSavedPassword")
        native = {"native": "true", "static": "false"}
        r8.verify_jni(set(), {(*key, "(II[B)V"): native}, {}, set(), set(), set(), (), (), signatures)
        for wrong in ("(IILjava/lang/String;)V", "(JI[B)V", "(II[B)I"):
            with self.subTest(wrong=wrong), self.assertRaisesRegex(ValueError, "does not match its C"):
                r8.verify_jni(set(), {(*key, wrong): native}, {}, set(), set(), set(), (), (), signatures)
        configure = (r8.APP_PACKAGE + "DsdNative", "nativeConfigure")
        with self.assertRaisesRegex(ValueError, "does not match its C"):
            r8.verify_jni(set(), {(*configure, "([Ljava/lang/Integer;J)I"): native}, {}, set(), set(), set(), (), (),
                          signatures)

    def test_production_contract_reads_descriptors_and_all_native_exports(self):
        upcalls, downcalls = r8.jni_contract(ROOT)
        self.assertIn(START, upcalls)
        self.assertIn((r8.APP_PACKAGE + "DecoderService", "lifecycleStatus", "()Ljava/lang/String;"), upcalls)
        self.assertIn((r8.APP_PACKAGE + "DecoderService", "retireAttempts", "(J)Z"), upcalls)
        self.assertIn((r8.APP_PACKAGE + "DocumentCopies", "copyFileToDocument",
                       "(Landroid/content/ContentResolver;Ljava/lang/String;Ljava/lang/String;)Z"), upcalls)
        # The backup's restore reads through the import copies (#831): the old backup read has no caller and no keep.
        self.assertNotIn("copyDocumentToFile", {name for _, name, _ in upcalls})
        self.assertIn((r8.APP_PACKAGE + "DocumentCopies", "probeImportDocument",
                       "(Landroid/content/ContentResolver;JLjava/lang/String;J)Ljava/lang/String;"), upcalls)
        # The host's poll for a document another app opened with DSD-neo (#831).
        self.assertIn((r8.APP_PACKAGE + "IncomingDocuments", "take", "()Ljava/lang/String;"), upcalls)
        self.assertIn(NATIVE, downcalls)
        self.assertIn((r8.APP_PACKAGE + "DsdNative", "nativeHostDiagnostic"), downcalls)
        self.assertIn((r8.APP_PACKAGE + "DsdNative", "nativeQuitUi"), downcalls)
        self.assertIn(QT_DENSITY, upcalls)
        self.assertIn((r8.APP_PACKAGE + "AppSupport", "activityDensity", "(Landroid/content/Context;)F"), upcalls)
        # GPS roaming (#786): the switch stop, the stop generation, the location feed and its prompt and settings.
        for owner, name, signature in (
            ("DecoderService", "stopDecoderForSwitch", "(Landroid/content/Context;)V"),
            ("DecoderService", "userStopGeneration", "()J"),
            ("LocationStream", "startStream", "(Landroid/content/Context;)V"),
            ("LocationStream", "stopStream", "()V"),
            ("LocationStream", "pollStream", "()Ljava/lang/String;"),
            ("LocationStream", "foregroundEpoch", "()J"),
            ("LocationPermission", "requestRoamingPermission", "(Landroid/app/Activity;J)V"),
            ("LocationPermission", "openAppLocationSettings", "(Landroid/app/Activity;)V"),
            ("LocationPermission", "openLocationSourceSettings", "(Landroid/app/Activity;)V"),
        ):
            with self.subTest(name=name):
                self.assertIn((r8.APP_PACKAGE + owner, name, signature), upcalls)

    def test_counter_helper_counts_as_a_static_long_upcall(self):
        # #786: the roaming counters are read through read_static_counter(), a checked static ()J call.
        definition = 'qint64\nread_static_counter(const char* owner, const char* name) {\n    return -1;\n}\n'
        export = "extern \"C\" void Java_io_github_arancormonk_dsdneo_DsdNative_nativeRun(JNIEnv*, jclass) {}\n"
        owner = 'constexpr const char* kService = "io/github/arancormonk/dsdneo/DecoderService";\n'
        with tempfile.TemporaryDirectory(prefix="dsd-r8-src-") as temp:
            root = Path(temp)
            (root / "android").mkdir()
            source = root / "android/host.cpp"
            source.write_text(owner + definition + export +
                              'qint64 g() { return read_static_counter(kService, "userStopGeneration"); }\n')
            upcalls, _ = r8.jni_contract(root)
            self.assertEqual(upcalls, {(r8.APP_PACKAGE + "DecoderService", "userStopGeneration", "()J")})
            # A call the scanner cannot read fails loudly instead of dropping the method from the contract.
            source.write_text(owner + definition + export +
                              "qint64 g(const char* n) { return read_static_counter(kService, n); }\n")
            with self.assertRaisesRegex(ValueError, "Unrecognized read_static_counter"):
                r8.jni_contract(root)

    def test_import_copy_entry_points_are_kept(self):
        # DecoderHostAndroid calls these by literal name and descriptor from the import worker (#832, #831).
        kept = kept_static_methods("DocumentCopies")
        for entry in (
            ("copyImportDocument", "(Landroid/content/ContentResolver;JLjava/lang/String;Ljava/lang/String;J)I"),
            ("cancelImport", "(J)V"),
            ("importProgress", "(J)[J"),
            ("importName", "(J)Ljava/lang/String;"),
            ("importNoSpace", "(J)Z"),
            ("forgetImport", "(J)V"),
            # The probe of a document opened from another app (#831), on the same request ids.
            ("probeImportDocument", "(Landroid/content/ContentResolver;JLjava/lang/String;J)Ljava/lang/String;"),
        ):
            with self.subTest(entry=entry):
                self.assertIn(entry, kept)
        self.assertIn(
            ("copyFileToDocument", "(Landroid/content/ContentResolver;Ljava/lang/String;Ljava/lang/String;)Z"), kept)
        self.assertNotIn("copyDocumentToFile", {name for name, _ in kept})

    def test_static_keeps_match_the_native_upcalls(self):
        # A keep with no caller left keeps dead code alive (AppSupport.importDocumentToFiles after #832), and a caller
        # with no keep breaks once R8 renames the method.
        upcalls, _ = r8.jni_contract(ROOT)
        rules = (ROOT / "android/package/proguard-rules.pro").read_text(encoding="utf-8")
        classes = re.findall(r"-keep\S*\s+class\s+" + re.escape(r8.APP_PACKAGE.replace("/", ".")) + r"(\w+)\s*\{",
                             rules)
        self.assertIn("AppSupport", classes)
        self.assertIn("IncomingDocuments", classes)
        self.assertIn("LocationStream", classes)
        self.assertIn("LocationPermission", classes)
        for class_name in classes:
            called = {(name, signature) for owner, name, signature in upcalls
                      if owner == r8.APP_PACKAGE + class_name}
            with self.subTest(class_name=class_name):
                self.assertEqual(kept_static_methods(class_name), called)

    def test_mapping_requires_r8_and_class_mappings(self):
        r8.verify_mapping("# compiler: R8\nexample.Policy -> a.b:\n")
        for invalid in ("", "# compiler: D8\nexample.Policy -> a.b:\n", "# compiler: R8\n"):
            with self.subTest(mapping=invalid), self.assertRaises(ValueError):
                r8.verify_mapping(invalid)

    def test_metadata_requires_each_optimization(self):
        options = dict.fromkeys(("isObfuscationEnabled", "isOptimizationsEnabled", "isShrinkingEnabled"), True)
        metadata = {"options": options, "resourceOptimization": {"isOptimizedShrinkingEnabled": True}}
        r8.verify_metadata(metadata)
        for option in options:
            with self.subTest(option=option), self.assertRaises(ValueError):
                r8.verify_metadata({**metadata, "options": {**options, option: False}})
        with self.assertRaisesRegex(ValueError, "resource shrinking"):
            r8.verify_metadata({"options": options})
        for invalid in ({}, [], {"options": []}, {"options": options, "resourceOptimization": []}):
            with self.subTest(metadata=invalid), self.assertRaises(ValueError):
                r8.verify_metadata(invalid)


if __name__ == "__main__":
    unittest.main()
