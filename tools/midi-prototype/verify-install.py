"""Verify the disposable x64 install tree without editing it (Python 3)."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("install", type=Path)
    parser.add_argument("fixtures", type=Path)
    parser.add_argument("wrong_arch_dll", type=Path)
    parser.add_argument("--runtime", default="libfluidsynth-3.dll")
    parser.add_argument("--dependency", default="sndfile.dll")
    args = parser.parse_args()
    install, fixtures, wrong = (x.resolve(strict=True) for x in
                                (args.install, args.fixtures, args.wrong_arch_dll))
    env = dict(os.environ, SDL_AUDIODRIVER="dummy")

    def run(exe, *params, cwd, reason=None):
        result = subprocess.run([str(exe), *map(str, params)], cwd=cwd, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                encoding="utf-8", errors="replace", timeout=40)
        print(result.stdout, end="", flush=True)
        if reason is not None:
            if result.returncode != 1 or reason not in result.stdout:
                raise RuntimeError(f"Expected controlled {reason!r} failure, got {result.returncode}")
        elif result.returncode != 0:
            raise RuntimeError(f"Expected success, got {result.returncode}")

    with tempfile.TemporaryDirectory(prefix="degrade-", dir=install.parent) as temp:
        root = Path(temp)
        outside = root / "other-working-dir"
        outside.mkdir()
        # Even a known-good module in the CWD must not mask a damaged installation.
        for name in (args.runtime, args.dependency):
            shutil.copyfile(install / "midi-runtime" / name, outside / name)
        exe = install / "midi-probe.exe"
        run(exe, "selftest", fixtures, cwd=outside)
        run(exe, "play", fixtures / "device.mid", 0, 920, cwd=outside)

        broken = root / "搬移-安装目录"
        runtime = broken / "midi-runtime"
        runtime.mkdir(parents=True)
        clone = broken / exe.name
        shutil.copyfile(exe, clone)
        assets = list((install / "midi-runtime").glob("default.*"))
        assert len(assets) == 1
        default_bank = assets[0]
        for label, exclude, error in (
            ("missing-main", args.runtime, "MIDI runtime unavailable"),
            ("missing-dependency", args.dependency, "MIDI runtime unavailable"),
            ("wrong-architecture", None, "MIDI runtime unavailable"),
            ("missing-bank", default_bank.name, "Cannot load MIDI SoundFont"),
        ):
            for old in runtime.iterdir():
                old.unlink()  # files copied into this temporary test directory only
            for f in (install / "midi-runtime").glob("*.dll"):
                if f.name != exclude:
                    shutil.copyfile(wrong if label == "wrong-architecture" and f.name == args.runtime else f,
                                    runtime / f.name)
            if exclude != default_bank.name:
                shutil.copyfile(default_bank, runtime / default_bank.name)
            run(clone, "wav", fixtures / "test.wav", cwd=outside)
            run(clone, "play", fixtures / "device.mid", cwd=outside, reason=error)
            print(f"{label}: WAV rendered; only MIDI failed", flush=True)

        # Validate positive playback/UTF-8 from the copied install as well.
        shutil.copyfile(default_bank, runtime / default_bank.name)
        run(clone, "play", fixtures / "device.mid", 0, 920, cwd=outside)
        print("relocated Unicode install: MIDI rendered", flush=True)


if __name__ == "__main__":
    main()
