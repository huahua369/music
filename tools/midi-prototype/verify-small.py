"""Check the opt-in Gervill bank in a disposable copy of a probe install."""
import argparse
import re
import shutil
import subprocess
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("install", type=Path)
    parser.add_argument("fixtures", type=Path)
    parser.add_argument("gervill", type=Path)
    args = parser.parse_args()
    install, fixtures, gervill = (p.resolve(strict=True)
                                  for p in (args.install, args.fixtures, args.gervill))

    with tempfile.TemporaryDirectory(prefix="verify-small-", dir=install.parent) as temp:
        root = Path(temp)
        cwd = root / "outside"
        (cwd / "midi-runtime").mkdir(parents=True)
        shutil.copyfile(gervill, cwd / "midi-runtime/gervill.sf2")
        runtime = root / "音色验证/midi-runtime"
        runtime.mkdir(parents=True)
        exe = runtime.parent / "midi-probe.exe"
        shutil.copyfile(install / exe.name, exe)
        shutil.copyfile(install / "midi-runtime/default.sf3", runtime / "default.sf3")

        candidate = runtime / "gervill.sf2"
        changed = bytearray(gervill.read_bytes())
        # Modify an actual PCM byte, not the RIFF/table layout. Below, the
        # same file must still pass the ordinary user PCM policy.
        changed[changed.index(b"smpl", changed.index(b"sdta")) + 8] ^= 1
        altered_user = root / "valid-different.sf2"
        altered_user.write_bytes(changed)
        invalid_user = root / "invalid.sf2"
        invalid_user.write_text("This is not a SoundFont.\n", encoding="ascii")

        def run(label, *paths, mode="verified-render-small", midi="pcm-first.mid",
                bank=None, error=None, fallback=False):
            proc = subprocess.run([exe, mode, fixtures / midi, *paths],
                                  cwd=cwd, capture_output=True, text=True, encoding="utf-8",
                                  errors="replace", timeout=40)
            lines = proc.stderr.splitlines()
            notices = [line for line in lines if line.startswith("verified-render: user bank rejected:")]
            renders = re.findall(r"^verified-render: bank=(\S+) frames=(\d+) peak=(\S+) .*"
                                 r" callbacks=(\S+) sample_bytes=(\d+) low_bytes=(\d+)$",
                                 proc.stdout, re.MULTILINE)
            terminal = [line for line in lines if line.startswith("midi-probe: ")]
            if error is not None:
                prefix = "midi-probe: " + ("verified-render-small: " if mode.endswith("-small") else "")
                ok = proc.returncode == 1 and not proc.stdout and terminal == [prefix + error]
            else:
                ok = proc.returncode == 0 and not terminal and len(renders) == 1
                if ok:
                    name, frames, peak, callbacks, samples, low = renders[0]
                    ok = (name == bank and int(frames) == 76800 and 1e-5 < float(peak) < float("inf")
                          and callbacks == "1/1" and int(samples) > 0)
                    if bank in ("default-gervill", "user-pcm"):
                        ok = ok and samples == "1867136" and low == "0"
            if not ok or len(notices) != int(fallback):
                raise RuntimeError(f"{label}: unexpected result {proc.returncode}\n{proc.stdout}{proc.stderr}")
            print(f"{label}: {proc.stdout.strip() or error}", flush=True)

        candidate.write_bytes(changed)
        bad_hash = "Gervill candidate SHA-256 mismatch"
        # No DLL is present yet: these diagnostics establish gate order.
        run("changed candidate", error=bad_hash)
        run("rejected user and changed candidate", invalid_user, error=bad_hash, fallback=True)
        run("valid user and missing DLL", altered_user, error="MIDI runtime unavailable (Win32 126)")
        run("long MIDI rejected before bank", invalid_user, midi="long.mid",
            error="Verified render needs a fixture shorter than 30 seconds")

        for dll in (install / "midi-runtime").glob("*.dll"):
            shutil.copyfile(dll, runtime / dll.name)
        run("changed candidate with working SF3 and CWD copy", error=bad_hash)
        run("SF3 baseline independent of changed candidate", mode="verified-render", bank="default-sf3")
        run("valid user PCM independent of changed candidate", altered_user, bank="user-pcm")
        # All further changes are to the scratch copy only.
        candidate.unlink()
        run("missing candidate with working SF3 and CWD copy", error="Cannot open SoundFont")
        shutil.copyfile(gervill, candidate)
        run("both banks present; select Gervill", bank="default-gervill")
        run("both banks present; select SF3", mode="verified-render", bank="default-sf3")
        (runtime / "default.sf3").unlink()
        run("missing SF3 with working Gervill", mode="verified-render", error="Cannot open SoundFont")
        run("pinned Gervill", bank="default-gervill")
        run("rejected user falls back to pinned Gervill", invalid_user, bank="default-gervill", fallback=True)


if __name__ == "__main__":
    main()
