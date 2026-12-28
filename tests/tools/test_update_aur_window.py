#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The AUR recipe's desktop window (tools/update_aur_window.py)."""

import importlib.util
import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("update_aur_window", ROOT / "tools/update_aur_window.py")
aur = importlib.util.module_from_spec(spec)
spec.loader.exec_module(aur)

RECIPE = ("pkgname=dsd-neo\ndepends=(\n    'openssl'\n    'curl'\n)\nmakedepends=(\n    'cmake'\n)\n"
          "build() {\n    cmake -B build -S src \\\n        -DCMAKE_INSTALL_PREFIX=/usr \\\n        -DBUILD_TESTING=OFF\n}\n")


class AurWindowTests(unittest.TestCase):
    def test_a_recipe_gains_the_window_once(self):
        updated = aur.update(RECIPE)
        self.assertIn("    'curl'\n    'qt6-base>=6.10'\n    'qt6-declarative>=6.10'\n)\nmakedepends=(\n    'cmake'\n)", updated)
        self.assertIn("        -DCMAKE_INSTALL_PREFIX=/usr \\\n        -DDSD_ENABLE_QT_UI=ON \\\n        -DBUILD_TESTING=OFF",
                      updated)
        self.assertEqual(aur.update(updated), updated)

    def test_the_minimum_is_the_builds(self):
        self.assertIn("set(DSD_QT_UI_MINIMUM {})".format(aur.MINIMUM), (ROOT / "cmake/QtUi.cmake").read_text())

    def test_an_older_minimum_is_raised(self):
        updated = aur.update(RECIPE.replace("'curl'", "'qt6-base>=6.9'"))
        self.assertEqual(updated.count("qt6-base"), 1)
        self.assertIn("    'qt6-base>=6.10'\n", updated)
        self.assertEqual(updated.count("qt6-declarative"), 1)

    def test_an_unknown_recipe_is_refused(self):
        for broken in (RECIPE.replace("depends=(\n    'openssl'", "depends=('openssl'", 1),
                       RECIPE.replace("-DCMAKE_INSTALL_PREFIX=/usr", "--install-prefix /usr"),
                       RECIPE.replace("-DBUILD_TESTING=OFF", "-DDSD_ENABLE_QT_UI=OFF")):
            with self.assertRaises(ValueError):
                aur.update(broken)


if __name__ == "__main__":
    unittest.main()
