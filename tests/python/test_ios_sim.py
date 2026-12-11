"""Contract and CLI tests for the Linux-native Apple simulator backend (ios.sim.*)."""

import json
import os
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def tomaccoctl_binary() -> Path | None:
    env = os.environ.get("TOMACCOCTL")
    if env and Path(env).is_file():
        return Path(env)
    for rel in ("build-product/tomaccoctl", "target/release/tomaccoctl", "target/debug/tomaccoctl"):
        candidate = ROOT / rel
        if candidate.is_file():
            return candidate
    return None


def make_fake_x86sim(directory: Path) -> Path:
    script = directory / "fake-x86sim"
    script.write_text(
        """#!/usr/bin/env python3
import json, sys

args = sys.argv[1:]
if args[:2] == ["check", "--json"]:
    print(json.dumps({
        "schema": 1,
        "ready": True,
        "checks": [
            {"name": "Darling", "level": "ok", "detail": "user namespace"},
            {"name": "GPU for phones", "level": "ok", "detail": "AMD Radeon RX 6900 XT"},
        ],
        "phones": [],
        "limits": {"can_boot": True, "reasons": []},
    }))
elif args[:3] == ["device", "list", "--json"]:
    print(json.dumps({
        "schema": 1,
        "phones": [
            {"name": "iphone18", "model": "iPhone 18 Pro", "running": True, "platform": "ios"},
            {"name": "ipadpro", "model": "iPad Pro 13-inch (M5)", "running": False, "platform": "ipados"},
        ],
    }))
elif args[:2] == ["device", "models"]:
    print("iPhone 18 Pro                      iPhone19,2   1206x2622 @3x")
    print("iPad Pro 13-inch (M5)              iPad17,4     2064x2752 @2x")
    print("iPad Pro 13-inch (M5)              iPad17,4     2064x2752 @2x")
    print("Apple Watch Ultra 4 (49mm)         Watch8,1     422x514 @2x")
    print("Apple TV 4K (4th generation)       AppleTV18,1  3840x2160 @2x")
    print("Apple Vision Pro                   RealityDevice14,1 3840x2160 @2x")
elif args[:2] == ["device", "create"]:
    print("created " + " ".join(args))
elif args[:2] == ["device", "delete"]:
    print("deleted " + args[2])
elif args[:2] == ["runtime", "list"]:
    print("24B8117      iOS 27.2 Simulator Runtime                  8.3 GB (downloaded)")
    print("24K150       tvOS 27.2 Simulator Runtime                 3.8 GB")
    print("24S118       watchOS 27.2 Simulator Runtime              3.9 GB")
    print("24N120       visionOS 27.2 Simulator Runtime             7.7 GB")
elif len(args) >= 4 and args[0] == "--phone" and args[2] == "snapshot":
    print(json.dumps({
        "schema": 1,
        "phone": args[1],
        "front": ["com.apple.Preferences"],
        "rev": "deadbeef12345678",
        "screen": [402, 874],
        "elements": [
            {"ref": "@e1", "role": "button", "label": "General", "id": "com.apple.settings.general", "frame": [0, 100, 402, 44], "enabled": True}
        ],
    }))
elif len(args) >= 3 and args[0] == "--phone" and args[2] == "ui":
    print("appearance: dark")
else:
    print("ok " + " ".join(args))
""",
        encoding="utf-8",
    )
    script.chmod(script.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return script


class IosSimSchemaTests(unittest.TestCase):
    def test_all_ios_sim_operations_exist_with_strict_schemas_and_annotations(self):
        ops = {op["name"]: op for op in json.loads((ROOT / "assets/operations.json").read_text(encoding="utf-8"))}
        expected_ro = {"ios.sim.status", "ios.sim.runtimes", "ios.sim.models", "ios.sim.list", "ios.sim.snapshot"}
        expected_destructive = {
            "ios.sim.install",
            "ios.sim.setup_xcode",
            "ios.sim.runtime_fetch",
            "ios.sim.create",
            "ios.sim.delete",
            "ios.sim.start",
            "ios.sim.stop",
            "ios.sim.install_app",
            "ios.sim.test",
        }
        expected_non_destructive_mutating = {"ios.sim.freeze", "ios.sim.thaw", "ios.sim.control"}
        for name in expected_ro | expected_destructive | expected_non_destructive_mutating:
            self.assertIn(name, ops, f"Missing operation {name}")
            op = ops[name]
            self.assertEqual(op["inputSchema"]["additionalProperties"], False, name)
            ann = op["annotations"]
            if name in expected_ro:
                self.assertTrue(ann["readOnlyHint"], name)
                self.assertFalse(ann["destructiveHint"], name)
            elif name in expected_destructive:
                self.assertFalse(ann["readOnlyHint"], name)
                self.assertTrue(ann["destructiveHint"], name)
            else:
                self.assertFalse(ann["readOnlyHint"], name)
                self.assertFalse(ann["destructiveHint"], name)


class IosSimCliTests(unittest.TestCase):
    def call(self, op: str, args: dict, env: dict) -> dict:
        cli = tomaccoctl_binary()
        if not cli:
            self.skipTest("tomaccoctl binary not built yet")
        res = subprocess.run(
            [str(cli), "call", op, json.dumps(args)],
            env=env,
            capture_output=True,
            text=True,
            timeout=30,
        )
        return json.loads(res.stdout)

    def test_ios_sim_lifecycle_and_device_list_with_fake_engine(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            fake = make_fake_x86sim(root)
            env = {
                **os.environ,
                "TOMACCO_HOME": str(root / "tomacco-home"),
                "TOMACCO_X86SIM": str(fake),
                "XDG_DATA_HOME": str(root / "xdg-data"),
            }

            status = self.call("ios.sim.status", {}, env)
            self.assertTrue(status["ok"], status)
            self.assertTrue(status["result"]["installed"])
            self.assertTrue(status["result"]["ready"])
            self.assertIn("gpu_transport", status["result"]["host"])

            models_all = self.call("ios.sim.models", {"platform": "all"}, env)
            self.assertTrue(models_all["ok"], models_all)
            # Duplicate iPad Pro line must be deduplicated; all 5 Apple platforms parsed.
            self.assertEqual(models_all["result"]["count"], 5)
            by_plat = {m["platform"]: m for m in models_all["result"]["models"]}
            self.assertEqual(by_plat["ios"]["profile_id"], "18pro")
            self.assertEqual(by_plat["ipados"]["profile_id"], "ipadpro13")
            self.assertEqual(by_plat["watchos"]["profile_id"], "watchultra")
            self.assertEqual(by_plat["tvos"]["profile_id"], "appletv4k")
            self.assertEqual(by_plat["visionos"]["profile_id"], "visionpro")

            runtimes = self.call("ios.sim.runtimes", {"platform": "all"}, env)
            self.assertTrue(runtimes["ok"], runtimes)
            rt_by_build = {r["build"]: r for r in runtimes["result"]["runtimes"]}
            self.assertTrue(rt_by_build["24B8117"]["installed"])
            self.assertEqual(rt_by_build["24B8117"]["size"], "8.3 GB")
            self.assertEqual(rt_by_build["24B8117"]["name"], "iOS 27.2 Simulator Runtime")
            self.assertFalse(rt_by_build["24K150"]["installed"])

            created = self.call(
                "ios.sim.create",
                {"name": "tv4k", "model": "Apple TV 4K (4th generation)", "runtime": "24K150"},
                env,
            )
            self.assertTrue(created["ok"], created)
            self.assertIn("--ios 24K150", created["result"]["output"])

            models = self.call("ios.sim.models", {"platform": "ios"}, env)
            self.assertTrue(models["ok"], models)
            self.assertEqual(models["result"]["count"], 1)
            self.assertEqual(models["result"]["models"][0]["name"], "iPhone 18 Pro")

            listed = self.call("ios.sim.list", {}, env)
            self.assertTrue(listed["ok"], listed)
            self.assertEqual(listed["result"]["count"], 2)
            self.assertEqual(listed["result"]["devices"][0]["id"], "sim:iphone18")
            self.assertEqual(listed["result"]["devices"][0]["state"], "booted")
            self.assertEqual(listed["result"]["devices"][0]["profile_id"], "18pro")
            self.assertEqual(listed["result"]["devices"][1]["profile_id"], "ipadpro13")
            self.assertEqual(listed["result"]["devices"][1]["device_family"], "ipad")

            dev_list = self.call("device.list", {"platform": "ios"}, env)
            self.assertTrue(dev_list["ok"], dev_list)
            sim_rows = {d["id"]: d for d in dev_list["result"]["devices"] if d.get("simulator")}
            self.assertIn("sim:iphone18", sim_rows)
            self.assertEqual(sim_rows["sim:iphone18"]["profile_id"], "18pro")

            info = self.call("device.info", {"platform": "ios", "device": "sim:iphone18"}, env)
            self.assertTrue(info["ok"], info)
            self.assertEqual(info["result"]["id"], "sim:iphone18")

            app_bundle = root / "Demo.app"
            app_bundle.mkdir()
            inst = self.call("device.install", {"platform": "ios", "device": "sim:iphone18", "paths": [str(app_bundle)]}, env)
            self.assertTrue(inst["ok"], inst)
            self.assertIn("id", inst["result"])

            launch = self.call("device.app", {"platform": "ios", "device": "sim:iphone18", "bundle_id": "com.example.demo", "action": "launch"}, env)
            self.assertTrue(launch["ok"], launch)

            fidelity = self.call("ios.sim.control", {"device": "sim:iphone18", "action": "fidelity", "value": "fast"}, env)
            self.assertTrue(fidelity["ok"], fidelity)
            self.assertEqual(fidelity["result"]["mode"], "fast")

            cloned = self.call("ios.sim.control", {"device": "sim:iphone18", "action": "clone", "value": "iphone18-copy"}, env)
            self.assertTrue(cloned["ok"], cloned)
            self.assertEqual(cloned["result"]["clone"], "sim:iphone18-copy")

            snap = self.call("ios.sim.snapshot", {"device": "sim:iphone18"}, env)
            self.assertTrue(snap["ok"], snap)
            self.assertEqual(snap["result"]["rev"], "deadbeef12345678")

            bad_del = self.call("ios.sim.delete", {"device": "sim:iphone18", "confirm": "wrong"}, env)
            self.assertFalse(bad_del["ok"])
            self.assertEqual(bad_del["error"]["code"], "confirmation_required")

            good_del = self.call("ios.sim.delete", {"device": "sim:iphone18", "confirm": "iphone18", "stop": True}, env)
            self.assertTrue(good_del["ok"], good_del)
            self.assertTrue(good_del["result"]["deleted"])

            ui = self.call("ios.sim.control", {"device": "sim:iphone18", "action": "ui", "setting": "appearance", "value": "dark"}, env)
            self.assertTrue(ui["ok"], ui)
            self.assertIn("dark", ui["result"]["output"])


if __name__ == "__main__":
    unittest.main()
