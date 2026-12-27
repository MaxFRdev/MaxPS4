#!/usr/bin/env python3
"""Verdicts of scripts/maxps4-autotest.py from report texts, without an iPhone."""
import importlib.util
import os
import unittest

spec = importlib.util.spec_from_file_location(
    "autotest", os.path.join(os.path.dirname(os.path.abspath(__file__)), "maxps4-autotest.py"))
autotest = importlib.util.module_from_spec(spec)
spec.loader.exec_module(autotest)

LIVE = (
    "Fonctions PS4 manquantes appelées : 2 sur 40 absentes · sceA · sceB\n"
    "Depuis le démarrage du JIT : 121 s · dernier ticket VideoOut 7 · images affichées 6000 · flips sans image 0\n"
    "Cadence : jeu 50.0 images/s · affichées 50.0/s · rendu Metal 40 % · fenêtre 1.0 s (+50 demandées, +50 affichées)\n"
    "Cadence : jeu 60.0 images/s · affichées 58.0/s · rendu Metal 40 % · fenêtre 1.0 s (+60 demandées, +58 affichées)\n"
)


class Verdicts(unittest.TestCase):
    def test_measures(self):
        found = autotest.measures(LIVE)
        self.assertEqual(found["seconds"], 121)
        self.assertEqual(found["displayed"], 6000)
        self.assertAlmostEqual(found["game_fps"], 55.0)
        self.assertAlmostEqual(found["shown_fps"], 54.0)
        self.assertEqual(found["missing_called"], 2)

    def test_pass(self):
        result = autotest.judge("CUSA1", LIVE, None, None, 20, None, 25)
        self.assertEqual(result["verdict"], "PASS")
        self.assertEqual(result["reasons"], [])

    def test_stopped_or_closed_fails(self):
        self.assertEqual(autotest.judge("CUSA1", LIVE, "final", None, 1, None, 25)["verdict"], "FAIL")
        self.assertEqual(autotest.judge("CUSA1", LIVE, None, "closed", 1, None, 25)["verdict"], "FAIL")

    def test_never_started_fails(self):
        result = autotest.judge("CUSA1", None, None, None, 1, None, 25)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("never started", result["reasons"][0])
        result = autotest.judge("CUSA1", "Chargement du jeu", None, None, 1, None, 25)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("the JIT never started", result["reasons"])

    def test_no_image_or_slow_fails(self):
        dark = LIVE.replace("images affichées 6000", "images affichées 0")
        self.assertIn("no image shown", autotest.judge("CUSA1", dark, None, None, 1, None, 25)["reasons"])
        self.assertEqual(autotest.judge("CUSA1", LIVE, None, None, 56, None, 25)["verdict"], "FAIL")

    def test_current_report_and_freeze(self):
        # The current live report's wording (copies acquittées), and a game
        # that showed frames then froze (Sleeping Dogs, 2026-12-23).
        live = (
            "Depuis le démarrage du JIT : 184 s · dernier ticket VideoOut 2405 · copies acquittées 2402 · flips sans image 0\n"
            "Cadence VideoOut : jeu 0.0 images/s · copies acquittées 0.0/s · rendu Metal 0 % · fenêtre 1.0 s\n"
            "Présentation Metal réelle (dernière fenêtre) : 0.0 images/s · p95 n/d · mesure il y a 0.9 s\n"
            "Présentation Metal réelle (dernière fenêtre active) : 11.0 images/s · p95 66.68 ms · mesure il y a 66.0 s\n")
        found = autotest.measures(live)
        self.assertEqual(found["displayed"], 2402)
        self.assertEqual(found["game_fps"], 0.0)
        self.assertEqual(found["frozen_for"], 66.0)
        result = autotest.judge("CUSA01004", live, None, None, 1, None, 25)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertEqual(result["reasons"],
                         ["frozen: no new image for 66 s, about 118 s after the JIT started (it ran at 11.0 images/s before)"])
        running = live.replace("mesure il y a 66.0 s", "mesure il y a 0.5 s").replace("jeu 0.0 images/s · copies acquittées 0.0/s",
                                                                                     "jeu 11.0 images/s · copies acquittées 11.0/s")
        self.assertEqual(autotest.judge("CUSA01004", running, None, None, 1, None, 25)["verdict"], "PASS")

    def test_regression_against_last_pass(self):
        self.assertEqual(autotest.judge("CUSA1", LIVE, None, None, 1, {"game_fps": 80.0}, 25)["verdict"], "REGRESSION")
        self.assertEqual(autotest.judge("CUSA1", LIVE, None, None, 1, {"game_fps": 70.0}, 25)["verdict"], "PASS")


class ClosureTime(unittest.TestCase):
    def test_stamp(self):
        import time
        self.assertEqual(autotest.closure_time("CUSA01004-fermeture-20261218-175621.txt"),
                         time.mktime(time.strptime("20261218-175621", "%Y%m%d-%H%M%S")))
        self.assertIsNone(autotest.closure_time("CUSA01004-20261218-175621.txt"))
        self.assertIsNone(autotest.closure_time("CUSA01004-en-cours.txt"))


if __name__ == "__main__":
    unittest.main()
