"""Regression checks using the local server started by gcs-binary-cache.sh."""

import json
import pathlib
import signal
import subprocess
import sys
import time
import unittest


server_dir = pathlib.Path(sys.argv[1])
config_nix = sys.argv[2]


def run(*args, check=True):
    result = subprocess.run(args, capture_output=True, text=True, timeout=30)
    if check and result.returncode:
        raise AssertionError(f"{args} failed ({result.returncode}):\n{result.stderr}")
    return result


class GCSRegressions(unittest.TestCase):
    def test_upload_checksum_failure(self):
        payload = server_dir / "bad-upload-payload"
        payload.write_text("an upload whose response has the wrong checksum")
        store_path = run("nix-store", "--add", str(payload)).stdout.strip()

        def uploads(prefix):
            requests = map(json.loads, (server_dir / "requests").read_text().splitlines())
            return [r["name"] for r in requests if r["method"] == "POST" and (r["name"] or "").startswith(prefix + "/")]

        for prefix, concurrent_replacement in [("bad-upload", False), ("replaced-upload", True)]:
            with self.subTest(prefix=prefix):
                command = ["nix", "copy", "--to", f"gs://test/{prefix}?compression=none", store_path]
                fault = server_dir / "bad-upload-response"
                replacement = server_dir / "replace-upload"
                fault.touch()
                if concurrent_replacement:
                    replacement.touch()
                try:
                    result = run(*command, check=False)
                finally:
                    fault.unlink()
                    replacement.unlink(missing_ok=True)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("checksum mismatch uploading", result.stderr)
                self.assertFalse(any(name.endswith(".narinfo") for name in uploads(prefix)))

                run(*command)
                names = uploads(prefix)
                # A retry uploads the NAR again unless the other writer's generation survived.
                self.assertEqual(sum("/nar/" in name for name in names), 1 if concurrent_replacement else 2)
                self.assertTrue(any(name.endswith(".narinfo") for name in names))

    def test_interrupt_stops_retries(self):
        marker = server_dir / "interrupted"
        release = server_dir / "release-interrupted"
        with subprocess.Popen(
            ["nix", "store", "info", "--store", "gs://interrupted/cache"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        ) as process:
            try:
                deadline = time.monotonic() + 5
                while not marker.exists():
                    self.assertIsNone(process.poll(), "Nix exited before the retry test started")
                    self.assertLess(time.monotonic(), deadline, "Nix never contacted the test server")
                    time.sleep(0.01)
                process.send_signal(signal.SIGINT)
                release.touch()
                _, stderr = process.communicate(timeout=5)
                self.assertNotEqual(process.returncode, 0, stderr)
                self.assertIn("interrupted by the user", stderr)
                requests = [json.loads(line) for line in (server_dir / "requests").read_text().splitlines()]
                attempts = [r for r in requests if "/b/interrupted/" in r["path"]]
                self.assertEqual(len(attempts), 1, f"GCS retried after SIGINT: {attempts}")
            finally:
                release.touch()
                if process.poll() is None:
                    process.kill()
                    process.communicate()

    def test_build_log_with_query_characters(self):
        # '?' and '=' are valid in store path names, but have meaning in URLs.
        expression = (
            f"with import {config_nix}; mkDerivation {{ "
            'name = "gcs?log=test"; buildCommand = "echo gcs-build-log; echo done > $out"; }'
        )
        output = run("nix-build", "--no-out-link", "--expr", expression).stdout.strip()
        derivation = run("nix-store", "--query", "--deriver", output).stdout.strip()
        run("nix", "store", "copy-log", "--to", "gs://test/logs", derivation)
        result = run("nix", "log", "--store", "gs://test/logs", derivation)
        self.assertIn("gcs-build-log", result.stdout)
        requests = [json.loads(line) for line in (server_dir / "requests").read_text().splitlines()]
        self.assertTrue(any(r["name"] == "logs/log/" + pathlib.Path(derivation).name for r in requests))


if __name__ == "__main__":
    unittest.main(argv=[sys.argv[0]])
