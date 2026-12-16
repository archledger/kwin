# SPDX-FileCopyrightText: 2026 Wisbendji Fimerlus <archledger236@gmail.com>
# SPDX-License-Identifier: GPL-2.0-or-later
import json
import os
import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


class SuiteWrapperTest(unittest.TestCase):
    SYSTEMS = ("arch", "neon", "nixos", "kde-master")

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.repo = self.root / "repo"
        self.repo.mkdir()
        self.git("init", "-q")
        self.git("config", "user.name", "Fixture")
        self.git("config", "user.email", "fixture@example.invalid")
        self.git("config", "commit.gpgsign", "false")
        (self.repo / "CMakeLists.txt").write_text('set(PROJECT_VERSION "6.8.80")\n')
        (self.repo / ".github/ci").mkdir(parents=True)
        for name in ("Containerfile", *(f"Containerfile.{d}" for d in self.SYSTEMS)):
            (self.repo / ".github/ci" / name).write_text("Untrusted candidate recipe\n")
        self.git("add", ".")
        self.git("commit", "-qm", "fixture")
        self.bin = self.root / "bin"
        self.bin.mkdir()
        self.capture = self.root / "podman.json"
        (self.bin / "find").write_text("#!/bin/sh\nprintf '/dev/dri/renderDtest\\n'\n")
        (self.bin / "podman").write_text(
            "#!/usr/bin/python3\nimport json,os,sys\n"
            "open(os.environ['CAPTURE'],'w').write(json.dumps(sys.argv[1:]))\n"
            "raise SystemExit(99)\n"
        )
        for path in self.bin.iterdir():
            path.chmod(0o755)
        self.ci = Path(__file__).resolve().parent
        self.work = self.root / "work"

    def git(self, *args):
        return subprocess.check_output(
            ["git", "-C", str(self.repo), *args], text=True, stderr=subprocess.PIPE
        )

    def run_wrapper(self, **variables):
        env = dict(
            os.environ,
            PATH=str(self.bin) + os.pathsep + os.environ["PATH"],
            CAPTURE=str(self.capture),
        )
        for name in ("DISTRO", "MEMCHECK", "KWIN_CI_RENDER"):
            env.pop(name, None)
        env.update(variables)
        return subprocess.run(
            ["bash", str(self.ci / "suites.sh"), str(self.repo), str(self.work)],
            capture_output=True,
            text=True,
            env=env,
            check=False,
        )

    def image_build(self, **variables):
        result = self.run_wrapper(**variables)
        self.assertNotEqual(
            result.returncode, 0
        )  # The fake builder always stops before building.
        args = json.loads(self.capture.read_text())
        self.assertEqual(args[0], "build")
        self.assertEqual(Path(args[-1]), self.ci)
        return args

    def test_image_recipe_comes_from_trusted_helper_directory(self):
        args = self.image_build()
        self.assertEqual(Path(args[args.index("-f") + 1]), self.ci / "Containerfile")
        self.assertEqual(args[args.index("-t") + 1], "localhost/kwin-fork-ci:fedora44")
        self.assertEqual(args[args.index("--build-arg") + 1], "FEDORA_RELEASE=44")

    def test_each_system_builds_its_own_trusted_recipe(self):
        expected = {
            "fedora44": ("Containerfile", ["FEDORA_RELEASE=44"]),
            "fedora45": ("Containerfile", ["FEDORA_RELEASE=45"]),
            **{name: (f"Containerfile.{name}", []) for name in self.SYSTEMS},
        }
        for name, (recipe, build_args) in expected.items():
            with self.subTest(system=name):
                self.capture.unlink(missing_ok=True)
                args = self.image_build(DISTRO=name)
                self.assertEqual(Path(args[args.index("-f") + 1]), self.ci / recipe)
                self.assertEqual(args[args.index("-t") + 1], f"localhost/kwin-fork-ci:{name}")
                self.assertEqual(
                    [args[i + 1] for i, arg in enumerate(args) if arg == "--build-arg"],
                    build_args,
                )
                # The KDE master image is Fedora 44's with KDE master dependencies: Fedora's env.sh.
                helper = "fedora" if name.startswith("fedora") or name == "kde-master" else name
                self.assertTrue((self.ci / recipe).is_file())
                self.assertTrue((self.ci / f"env-{helper}.sh").is_file())

    def test_unknown_system_or_option_is_refused_before_any_work(self):
        for variables in (
            {"DISTRO": "debian"},
            {"DISTRO": "../Containerfile"},
            {"DISTRO": "arch", "MEMCHECK": "1"},
            {"DISTRO": "nixos", "MEMCHECK": "1"},
            {"DISTRO": "kde-master", "MEMCHECK": "1"},
            {"KWIN_CI_RENDER": "gpu"},
        ):
            with self.subTest(**variables):
                result = self.run_wrapper(**variables)
                self.assertEqual(result.returncode, 64)
                self.assertFalse(self.capture.exists())
                self.assertFalse(self.work.exists())

    def test_software_render_device_ignores_the_render_node(self):
        result = self.run_wrapper(KWIN_CI_RENDER="software")
        self.assertNotEqual(result.returncode, 0)
        out = self.work / "out"
        if os.access("/dev/udmabuf", os.W_OK):
            self.assertEqual(
                (out / "render-device.txt").read_text(), "/dev/udmabuf (software)\n"
            )
            self.assertTrue(self.capture.exists())
        else:
            self.assertIn("device=1", (out / "STATUS").read_text())
            self.assertFalse(self.capture.exists())
        self.assertNotIn("renderDtest", result.stderr)

    def install_image_builder(self):
        # A builder that succeeds and an image that names IMAGE_USER; the first build container stops.
        (self.bin / "podman").write_text(
            "#!/usr/bin/python3\nimport json,os,sys\n"
            "args=sys.argv[1:]\n"
            "if args[0]=='build': raise SystemExit(0)\n"
            "if args[:2]==['image','inspect']:\n"
            "    print(os.environ.get('IMAGE_USER','') if 'User' in args[-1] else 'sha256:fixture')\n"
            "    raise SystemExit(0)\n"
            "if 'cat' in args: raise SystemExit(0)\n"
            "open(os.environ['CAPTURE'],'w').write(json.dumps(args))\n"
            "if os.environ.get('PARTIAL_CACHE'):\n"
            "    # CMake can leave a cache behind when configuration fails.\n"
            "    build=[a[:-len(':/build:rw,z')] for a in args if a.endswith(':/build:rw,z')][0]\n"
            "    open(os.path.join(build,'CMakeCache.txt'),'w').write('partial\\n')\n"
            "raise SystemExit(99)\n"
        )

    def test_failed_configure_leaves_no_cache_or_record(self):
        self.install_image_builder()
        result = self.run_wrapper(DISTRO="arch", PARTIAL_CACHE="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("kwin_ci_configure", json.loads(self.capture.read_text())[-1])
        self.assertIn("configure=1", (self.work / "out/STATUS").read_text())
        self.assertFalse((self.work / "build/CMakeCache.txt").exists())
        self.assertFalse((self.work / "build/kwin-ci-distro").exists())

    def build_container_args(self, image_user):
        self.install_image_builder()
        result = self.run_wrapper(IMAGE_USER=image_user)
        self.assertNotEqual(result.returncode, 0)
        return json.loads(self.capture.read_text())

    def test_build_directory_is_not_reused_for_another_system(self):
        self.install_image_builder()
        build = self.work / "build"
        for record, system, reused in (
            ("arch", "arch", True),
            (None, "fedora44", True),
            ("fedora44", "arch", False),
            (None, "nixos", False),
            # The same Fedora base, other KDE libraries: a release build is no master build.
            ("fedora44", "kde-master", False),
        ):
            with self.subTest(record=record, system=system):
                self.capture.unlink(missing_ok=True)
                shutil.rmtree(self.work, ignore_errors=True)
                self.git("worktree", "prune")
                build.mkdir(parents=True)
                (build / "CMakeCache.txt").write_text("fixture\n")
                if record:
                    (build / "kwin-ci-distro").write_text(record + "\n")
                result = self.run_wrapper(DISTRO=system)
                self.assertNotEqual(result.returncode, 0)
                if reused:
                    # Configure is skipped and the first container is the build.
                    self.assertIn("cmake --build", json.loads(self.capture.read_text())[-1])
                else:
                    self.assertFalse(self.capture.exists())
                    self.assertIn("configure=1", (self.work / "out/STATUS").read_text())
                    self.assertIn(f"configured for {record or 'fedora44'}, not {system}", result.stderr)

    def test_containers_run_as_the_invoking_user(self):
        for image_user in ("", "0:0", "neon"):
            with self.subTest(image_user=image_user):
                self.capture.unlink(missing_ok=True)
                args = self.build_container_args(image_user)
                self.assertEqual(args[0], "run")
                self.assertIn("--userns=keep-id", args)
                if image_user:
                    self.assertEqual(
                        args[args.index("--user") + 1], f"{os.getuid()}:{os.getgid()}"
                    )
                else:
                    self.assertNotIn("--user", args)

    def test_render_node_is_used_by_default(self):
        self.image_build()
        self.assertEqual(
            (self.work / "out/render-device.txt").read_text(), "/dev/dri/renderDtest\n"
        )

    def test_host_without_dri_uses_the_software_device(self):
        # GNU find on a missing starting point, as on a host without /dev/dri.
        (self.bin / "find").write_text(
            "#!/bin/sh\n"
            "echo \"find: '/dev/dri': No such file or directory\" >&2\n"
            "exit 1\n"
        )
        result = self.run_wrapper()
        self.assertNotEqual(result.returncode, 0)
        out = self.work / "out"
        if os.access("/dev/udmabuf", os.W_OK):
            self.assertEqual(
                (out / "render-device.txt").read_text(), "/dev/udmabuf (software)\n"
            )
            self.assertTrue(self.capture.exists())
        else:
            self.assertIn("device=1", (out / "STATUS").read_text())
            self.assertIn("no writable /dev/udmabuf", result.stderr)
            self.assertFalse(self.capture.exists())

    def test_existing_worktree_is_not_force_deleted(self):
        tree = self.work / "source"
        self.work.mkdir()
        self.git("worktree", "add", "-q", "--detach", str(tree), "HEAD")
        marker = tree / "unique-untracked-work"
        marker.write_text("keep")
        result = self.run_wrapper()
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(marker.exists())
        self.assertEqual(marker.read_text(), "keep")
        self.assertFalse(self.capture.exists())


class KdeMasterLaneTest(unittest.TestCase):
    """The KDE master lane (DISTRO=kde-master): the Fedora 44 image, the same steps, plus the pinned KDE
    master dependencies (kde-master-deps.txt) that kde-master-build.sh builds into it."""

    ci = Path(__file__).resolve().parent

    @staticmethod
    def instructions(path):
        """A Containerfile's instructions, continuation lines joined, comments dropped."""
        joined = re.sub(r"\\\n", " ", path.read_text())
        return [line.strip() for line in joined.splitlines() if line.strip() and not line.lstrip().startswith("#")]

    def pins(self):
        lines = (self.ci / "kde-master-deps.txt").read_text().splitlines()
        return [line.split() for line in lines if line.strip() and not line.lstrip().startswith("#")]

    def test_recipe_is_the_fedora_recipe_plus_the_master_dependencies(self):
        fedora = self.instructions(self.ci / "Containerfile")
        master = self.instructions(self.ci / "Containerfile.kde-master")
        # Every step of the Fedora image, in its order, then the dependencies, then Fedora's env.sh.
        self.assertEqual(fedora[-1], "COPY env-fedora.sh /etc/kwin-ci/env.sh")
        self.assertEqual(master[: len(fedora) - 1], fedora[:-1])
        self.assertEqual(master[-1], fedora[-1])
        extra = master[len(fedora) - 1 : -1]
        self.assertEqual(extra[0], "COPY kde-master-deps.txt kde-master-build.sh /")
        self.assertTrue(extra[1].startswith("RUN bash /kde-master-build.sh /kde-master-deps.txt /packages.tsv"))
        self.assertEqual(len(extra), 2)

    def test_dependencies_are_pinned_commits(self):
        pins = self.pins()
        self.assertTrue(pins)
        for pin in pins:
            with self.subTest(pin=pin):
                self.assertEqual(len(pin), 2)
                self.assertRegex(pin[0], r"^[a-z0-9][a-z0-9-]*$")
                self.assertRegex(pin[1], r"^[0-9a-f]{40}$")
        self.assertEqual(len({repo for repo, _ in pins}), len(pins))

    def test_required_upstream_api_pins(self):
        pins = dict(self.pins())
        self.assertEqual(pins["kglobalacceld"], "48a2e7eaacadd016051b774bbdcce84bfd1c2c9c")
        self.assertEqual(pins["kdecoration"], "04901a9d58513958cea6ac65a99d07a525a11d89")
        self.assertEqual(pins["plasma-wayland-protocols"], "81f22d75443d225e50d797f3888e2a6a3c308331")

    def test_master_build_installs_vulkan_tools(self):
        commit = "0123456789abcdef0123456789abcdef01234567"
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            bin_dir = root / "bin"
            bin_dir.mkdir()
            calls = root / "dnf-calls"
            (bin_dir / "dnf").write_text(f"#!/bin/sh\nprintf '%s\\n' \"$*\" >> '{calls}'\nexit 0\n")
            (bin_dir / "dnf").chmod(0o755)
            (bin_dir / "git").write_text("#!/bin/sh\nexit 1\n")
            (bin_dir / "git").chmod(0o755)
            deps = root / "deps.txt"
            deps.write_text(f"kdecoration {commit}\n")
            packages = root / "packages.tsv"
            packages.write_text("")
            env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"])
            result = subprocess.run(
                ["bash", str(self.ci / "kde-master-build.sh"), str(deps), str(packages)],
                capture_output=True, text=True, env=env, check=False,
            )
            self.assertEqual(result.returncode, 1)
            dnf_log = calls.read_text()
            self.assertRegex(dnf_log, r"install\b.*\bglslc\b")
            self.assertRegex(dnf_log, r"install\b.*\bmesa-vulkan-drivers\b")

    def test_dependency_fetches_use_official_namespaces(self):
        commit = "0123456789abcdef0123456789abcdef01234567"
        for repo, expected in (
            ("kdecoration", "https://invent.kde.org/plasma/kdecoration.git"),
            ("plasma-wayland-protocols", "https://invent.kde.org/libraries/plasma-wayland-protocols.git"),
        ):
            with self.subTest(repo=repo), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                bin_dir = root / "bin"
                bin_dir.mkdir()
                calls = root / "git-calls"
                (bin_dir / "git").write_text(
                    "#!/bin/sh\n"
                    "if [ \"$1\" = init ]; then exit 0; fi\n"
                    "printf '%s\\n' \"$@\" >> \"$CALLS\"\n"
                    "exit 1\n"
                )
                (bin_dir / "git").chmod(0o755)
                (bin_dir / "dnf").write_text("#!/bin/sh\nexit 0\n")
                (bin_dir / "dnf").chmod(0o755)
                deps = root / "deps.txt"
                deps.write_text(f"{repo} {commit}\n")
                packages = root / "packages.tsv"
                packages.write_text("")
                env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"], CALLS=str(calls))
                result = subprocess.run(
                    ["bash", str(self.ci / "kde-master-build.sh"), str(deps), str(packages)],
                    capture_output=True, text=True, env=env, check=False,
                )
                self.assertEqual(result.returncode, 1)
                self.assertIn(f"{expected}\n{commit}", calls.read_text())

    def test_protocol_version_from_project_declaration(self):
        commit = "cd65734cccdf2c60b2e446b0e6416400e697755d"
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            bin_dir = root / "bin"
            bin_dir.mkdir()
            (bin_dir / "git").write_text(
                "#!/usr/bin/python3\n"
                "import os, pathlib, sys\n"
                "args=sys.argv[1:]\n"
                "if args[0]=='init': pathlib.Path(args[2]).mkdir(parents=True, exist_ok=True)\n"
                "elif args[2]=='fetch': (pathlib.Path(args[1])/'CMakeLists.txt').write_text('project(PlasmaWaylandProtocols VERSION 1.23.0)\\n')\n"
                "elif args[2]=='rev-parse': print(os.environ['FAKE_COMMIT'])\n"
                "raise SystemExit(0)\n"
            )
            (bin_dir / "git").chmod(0o755)
            for tool in ("dnf", "cmake", "rpm", "rm"):
                (bin_dir / tool).write_text("#!/bin/sh\nexit 0\n")
                (bin_dir / tool).chmod(0o755)
            deps = root / "deps.txt"
            deps.write_text(f"plasma-wayland-protocols {commit}\n")
            packages = root / "packages.tsv"
            packages.write_text("")
            env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"], FAKE_COMMIT=commit)
            result = subprocess.run(
                ["bash", str(self.ci / "kde-master-build.sh"), str(deps), str(packages)],
                capture_output=True, text=True, env=env, check=False,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(packages.read_text(), f"kde-master:plasma-wayland-protocols\t{commit}\n")

    def test_malformed_pin_stops_the_build_before_anything_is_fetched(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            bin_dir = root / "bin"
            bin_dir.mkdir()
            calls = root / "calls"
            for tool in ("dnf", "git", "cmake", "rpm"):
                (bin_dir / tool).write_text(f"#!/bin/sh\necho {tool} >> '{calls}'\n")
                (bin_dir / tool).chmod(0o755)
            packages = root / "packages.tsv"
            packages.write_text("")
            env = dict(os.environ, PATH=str(bin_dir) + os.pathsep + os.environ["PATH"])
            for pins in (
                "kglobalacceld master\n",
                "kglobalacceld 2795d026a61b3c539c1b90c9035846b84ef31619 extra\n",
                "../kglobalacceld 2795d026a61b3c539c1b90c9035846b84ef31619\n",
                "kglobalacceld 2795d026\n",
                "# only a comment\n",
            ):
                with self.subTest(pins=pins):
                    deps = root / "deps.txt"
                    deps.write_text("kdecoration 0123456789abcdef0123456789abcdef01234567\n" + pins
                                    if "comment" not in pins else pins)
                    calls.unlink(missing_ok=True)
                    result = subprocess.run(
                        ["bash", str(self.ci / "kde-master-build.sh"), str(deps), str(packages)],
                        capture_output=True, text=True, env=env, check=False,
                    )
                    self.assertEqual(result.returncode, 1, result.stderr)
                    self.assertFalse(calls.exists(), "a tool ran before the pins were checked")
                    self.assertEqual(packages.read_text(), "")


if __name__ == "__main__":
    unittest.main()
