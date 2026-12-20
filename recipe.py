"""PHOS build recipe for the SM64 decomp (US).

Mirrors the asset generation of the decomp's Makefile / Makefile.split for a
non-N64 build with NO_SEGMENTED_MEMORY, using the build_tools Job framework.

Assumes this file sits in the decomp root, next to extract_assets.py and
assets.json, and that the app path passed to the recipe is that same folder.
Host requirements (same as the decomp): make, gcc, python3, a C preprocessor
(clang or cpp), and GNU as + objcopy for the host.
"""
import json
import os
import shutil
import subprocess
import sys
from abc import abstractmethod
from functools import lru_cache
from pathlib import Path

from . import extract_assets

from build_tools.env import ENV, SUB_ENV
from build_tools.job import Job, FileJob
from build_tools.recipe import AppRecipe


APP_DIR = Path(__file__).resolve().parent
VERSION = "us"
GEN_DIR = "generated"                 # target-independent outputs (textures, text, ...)
TARGET_GEN_DIR = f"{GEN_DIR}/{SUB_ENV}"   # outputs that depend on pointer size / endianness

GAME_DEFINES = (
    "NO_SEGMENTED_MEMORY",
    "VERSION_US=1",
    "F3D_OLD=1",
    "NON_MATCHING=1",
    "AVOID_UB=1",
    "_FINALROM=1",
    "_LANGUAGE_C",
    "GBI_FLOATS"
)

# Same order as the decomp's INCLUDE_DIRS: include, build, build/include, src, .
GAME_INCLUDES = (
    "include/",
    f"{GEN_DIR}/",
    f"{GEN_DIR}/include/",
    f"{TARGET_GEN_DIR}/",
    "src/",
    ".",
    "../../fpga/upGX/sdk/drivers/",
    "/usr/include/SDL2"
)


# --------------------------------------------------------------------------- #
# Source and asset lists                                                       #
# --------------------------------------------------------------------------- #

# Game code: the decomp's SRC_DIRS and GODDARD_SRC_DIRS, minus asm/ and lib/
# (libultra is implemented separately in app/portable).
GAME_SRC_DIRS = (
    "src/engine", "src/game", "src/audio", "src/menu", "src/buffers",
    "src/goddard", "src/goddard/dynlists",
    "actors", "levels", "bin", f"bin/{VERSION}", "data", "sound",
)

# Files whose whole body is #ifdef'd to another version (empty for US).
OTHER_VERSION_ONLY = {
    "src/audio/audio_session_presets_sh.c",
    "src/audio/load_sh.c",
    "src/audio/port_eu.c",
    "src/audio/port_sh.c",
    "src/audio/shindou_debug_prints.c",
    "src/audio/synthesis_sh.c",
    "src/game/cn_common_syms_1.c",
    "src/game/cn_common_syms_2.c",
}


def _rel(paths):
    return sorted(str(p.relative_to(APP_DIR)) for p in paths)


def game_sources() -> list[str]:
    files = []
    for d in GAME_SRC_DIRS:
        files += _rel((APP_DIR / d).glob("*.c"))
    for kind in ("leveldata", "script", "geo"):      # LEVEL_C_FILES
        files += _rel(APP_DIR.glob(f"levels/*/{kind}.c"))
    return [f for f in files if f not in OTHER_VERSION_ONLY]


@lru_cache(maxsize=None)
def version_assets() -> tuple[str, ...]:
    """Every asset extract_assets.py produces for VERSION (known before extraction)."""
    with open(APP_DIR / "assets.json") as f:
        table = json.load(f)
    return tuple(sorted(
        name for name, info in table.items()
        if not name.startswith("@") and isinstance(info[-1], dict) and VERSION in info[-1]
    ))


def skybox_names() -> list[str]:
    return [Path(a).stem for a in version_assets()
            if a.startswith("textures/skyboxes/") and a.endswith(".png")]


TEXTURE_FORMATS = {"rgba32", "rgba16", "ia16", "ia8", "ia4", "ia1", "i8", "i4"}


def texture_pngs() -> list[str]:
    """PNGs converted with n64graphics: <name>.<format>.png -> <name>.<format>.inc.c."""
    skip = ("textures/skyboxes/",   # skyconv
            "textures/ipl3_raw/",   # N64 boot code only
            "levels/ending/cake")   # skyconv
    return [a for a in version_assets()
            if a.endswith(".png") and not a.startswith(skip)
            and a.split(".")[-2] in TEXTURE_FORMATS]


def sound_samples() -> list[str]:
    return [a for a in version_assets() if a.startswith("sound/samples/") and a.endswith(".aiff")]


GENERATED_SOURCES = (
    f"{GEN_DIR}/assets/mario_anim_data.c",
    f"{GEN_DIR}/assets/demo_data.c",
    *(f"{GEN_DIR}/bin/{name}_skybox.c" for name in skybox_names()),
)


# --------------------------------------------------------------------------- #
# Host tools                                                                   #
# --------------------------------------------------------------------------- #

TOOLS = APP_DIR / "tools"
N64GRAPHICS = TOOLS / "sm64tools" / "n64graphics"
TEXTCONV = TOOLS / "textconv"
SKYCONV = TOOLS / "skyconv"
AIFF_EXTRACT_CODEBOOK = TOOLS / "aiff_extract_codebook"
VADPCM_ENC = TOOLS / "vadpcm_enc"
HOST_AS = os.environ.get("HOST_AS", "as")
HOST_OBJCOPY = os.environ.get("HOST_OBJCOPY", "objcopy")


def host_cpp() -> list[str]:
    """The decomp's CPP/CPPFLAGS: clang if installed, otherwise cpp."""
    if shutil.which("clang"):
        base = ["clang", "-E", "-P", "-x", "c"]
    else:
        base = ["cpp", "-P"]
    return [*base, "-Wno-trigraphs", "-D_LANGUAGE_ASSEMBLY",
            *(f"-I{i}" for i in GAME_INCLUDES), *(f"-D{d}" for d in GAME_DEFINES)]


@lru_cache(maxsize=None)
def target_layout() -> tuple[str, str]:
    """Endianness and pointer width of the *target* compiler, for assemble_sound.py.

    Equivalent to the decomp's determine-endian-bitwidth.c step, read from the
    compiler's predefined macros instead of an #error message.
    """
    env = ENV[SUB_ENV]
    out = subprocess.run([env["cc"], *env["cflags"], "-dM", "-E", "-x", "c", "-"],
                         input="", capture_output=True, text=True, check=True).stdout
    macros = dict(line.split(" ", 2)[1:] for line in out.splitlines()
                  if line.startswith("#define ") and line.count(" ") >= 2)
    endian = "big" if macros.get("__BYTE_ORDER__") == "__ORDER_BIG_ENDIAN__" else "little"
    bitwidth = str(int(macros["__SIZEOF_POINTER__"]) * 8)
    return endian, bitwidth


def run(command, *, cwd=APP_DIR, stdin: str | bytes | None = None, capture=False, text=True):
    result = subprocess.run([str(c) for c in command], cwd=cwd, check=True, input=stdin,
                            stdout=subprocess.PIPE if capture else None, text=text)
    return result.stdout


def write_atomic(path: Path, data: str | bytes):
    tmp = path.with_name(path.name + ".tmp")
    if isinstance(data, bytes):
        tmp.write_bytes(data)
    else:
        tmp.write_text(data)
    tmp.replace(path)


# --------------------------------------------------------------------------- #
# Jobs                                                                         #
# --------------------------------------------------------------------------- #

class ExtractAssetsJob(Job):
    def __init__(self, app_path):
        super().__init__("Extract SM64 assets")
        self.app_path = app_path

    def execute(self):
        previous = Path.cwd()
        try:
            os.chdir(self.app_path)
            extract_assets.main(["extract_assets", VERSION])
        finally:
            os.chdir(previous)


class BuildToolsJob(Job):
    """Build the decomp's host tools. Always runs: make owns their dependencies."""
    TARGETS = (
        ("tools", ("textconv", "skyconv", "aiff_extract_codebook", "vadpcm_enc")),
        ("tools/sm64tools", ("n64graphics",)),
    )

    def __init__(self, app_path):
        super().__init__("Build SM64 host tools")
        self.app_path = Path(app_path)

    def execute(self):
        for directory, targets in self.TARGETS:
            run(["make", "-s", "-C", directory, *targets], cwd=self.app_path)


class GenJob(Job):
    """Produce `outputs` from `inputs` by running host commands.

    Re-runs when an output or the .cmd record is missing, the signature (command
    line / options) changed, or any input (file or folder) is newer than the
    oldest output. Missing inputs make it run instead of raise, because they are
    produced by earlier jobs (extraction, tools).
    """
    def __init__(self, name, inputs, outputs):
        self.inputs = [Path(p) for p in inputs]
        self.outputs = [Path(p) for p in outputs]
        self.cmdfile = Path(f"{self.outputs[0]}.cmd")
        super().__init__(name)

    def signature(self) -> list:
        return []

    def should_run(self) -> bool:
        if not all(p.exists() for p in self.inputs):
            return True
        if not all(p.is_file() for p in self.outputs) or not self.cmdfile.is_file():
            return True
        if self.cmdfile.read_text() != json.dumps(self.signature()):
            return True
        oldest = min(p.stat().st_mtime_ns for p in self.outputs)
        return any(FileJob._newest_mtime(p) > oldest for p in self.inputs)

    def execute(self):
        for p in self.outputs:
            p.parent.mkdir(parents=True, exist_ok=True)
        self.cmdfile.unlink(missing_ok=True)
        self.generate()
        self.cmdfile.write_text(json.dumps(self.signature()))

    @abstractmethod
    def generate(self):
        pass


class CommandJob(GenJob):
    """Run one command that writes its outputs itself."""
    def __init__(self, name, command, inputs, outputs):
        self.command = [str(c) for c in command]
        super().__init__(name, inputs, outputs)

    def signature(self):
        return self.command

    def generate(self):
        run(self.command)


class StdoutJob(GenJob):
    """Run one command and save its stdout as the single output."""
    def __init__(self, name, command, inputs, output, transform=None):
        self.command = [str(c) for c in command]
        self.transform = transform
        super().__init__(name, inputs, [output])

    def signature(self):
        return self.command

    def generate(self):
        out = run(self.command, capture=True)
        if self.transform:
            out = self.transform(out)
        write_atomic(self.outputs[0], out)


class TextconvJob(GenJob):
    """[optional C preprocessor |] textconv <charmap> <input> <output>."""
    def __init__(self, name, charmap, source, output, cpp_args=None, extra_inputs=()):
        self.charmap, self.source, self.output = Path(charmap), Path(source), Path(output)
        self.cpp = None if cpp_args is None else [*host_cpp(), *cpp_args, str(self.source)]
        super().__init__(name, [TEXTCONV, self.charmap, self.source, *extra_inputs], [self.output])

    def signature(self):
        return [self.cpp, str(self.charmap)]

    def generate(self):
        if self.cpp is None:
            run([TEXTCONV, self.charmap, self.source, self.output])
        else:
            text = run(self.cpp, capture=True)
            run([TEXTCONV, self.charmap, "-", self.output], stdin=text)


class SequenceAsmJob(GenJob):
    """Sequence .s -> .m64: preprocess, assemble with the host as, keep .rodata."""
    def __init__(self, source, output):
        self.source = Path(source)
        self.obj = Path(output).with_suffix(".o")
        super().__init__(f"assemble {self.source.name}",
                         [self.source, APP_DIR / "include/seq_macros.inc"], [output])

    def signature(self):
        return [*host_cpp(), HOST_AS, HOST_OBJCOPY]

    def generate(self):
        asm = run([*host_cpp(), self.source], capture=True)
        run([HOST_AS, "-I", APP_DIR / "include", "-o", self.obj], stdin=asm)
        run([HOST_OBJCOPY, "-j", ".rodata", self.obj, "-O", "binary", self.outputs[0]])


class SampleJob(GenJob):
    """AIFF -> ADPCM codebook (.table) -> VADPCM-encoded .aifc."""
    def __init__(self, aiff, table, aifc):
        self.aiff, self.table = Path(aiff), Path(table)
        super().__init__(f"encode {self.aiff.parent.name}/{self.aiff.name}",
                         [self.aiff, AIFF_EXTRACT_CODEBOOK, VADPCM_ENC], [aifc, table])

    def generate(self):
        write_atomic(self.table, run([AIFF_EXTRACT_CODEBOOK, self.aiff], capture=True))
        run([VADPCM_ENC, "-c", self.table, self.aiff, self.outputs[0]])


class AssembleSoundJob(GenJob):
    """tools/assemble_sound.py for the current target's endianness and pointer size."""
    def __init__(self, name, args, inputs, outputs, sequence_globs=()):
        self.args = [str(a) for a in args]
        self.sequence_globs = sequence_globs   # resolved at run time (extracted files)
        super().__init__(name, [APP_DIR / "tools/assemble_sound.py", *inputs], outputs)

    def sequence_files(self) -> list[str]:
        return sorted(str(p) for g in self.sequence_globs for p in APP_DIR.glob(g))

    def signature(self):
        endian, bitwidth = target_layout()
        return [*self.args, *(f"-D{d}" for d in GAME_DEFINES),
                "--endian", endian, "--bitwidth", bitwidth]

    def generate(self):
        # Options may come in any order; non-option arguments after the fixed
        # positional ones are the sequence inputs.
        run([sys.executable, APP_DIR / "tools/assemble_sound.py",
             *self.signature(), *self.sequence_files()])


class BinToCJob(GenJob):
    """Binary file -> comma separated byte list (the decomp's hexdump rule)."""
    def __init__(self, source, output):
        super().__init__(f"bin -> c {Path(source).name}", [source], [output])

    def generate(self):
        data = self.inputs[0].read_bytes()
        write_atomic(self.outputs[0], "".join(f"0x{b:X}," for b in data) + "\n")


def _include_lines(text: str) -> str:
    """sed -E 's|(.+)|#include "\\1"|' for the level header list."""
    return "".join(f'#include "{line}"\n' if line else "\n" for line in text.splitlines())


# --------------------------------------------------------------------------- #
# Recipe                                                                       #
# --------------------------------------------------------------------------- #

class SM64Recipe(AppRecipe):
    NAME = "SM64"
    ICON = 'icon.png'

    DEFINES = GAME_DEFINES

    SOURCES = (
        "app/app_main.c",
        "app/portable/*.c",
        "../../fpga/upGX/sdk/drivers/*.c",
        "../../fpga/upGX/sdk/emulator/*.c",

        # SM64 game code and data (everything but libultra)
        *game_sources(),

        # Generated by get_asset_jobs()
        *GENERATED_SOURCES,
    )

    INCLUDES = (
        "app/portable/",
        *GAME_INCLUDES,
    )

    def get_asset_jobs(self) -> list[Job]:
        app = Path(self.app).resolve()
        gen = app / GEN_DIR
        tgen = app / TARGET_GEN_DIR
        cpp = host_cpp()

        jobs: list[Job] = [
            BuildToolsJob(app),
            ExtractAssetsJob(self.app),
        ]

        # Mario animations and demo inputs
        jobs += [
            StdoutJob("Generate Mario animation data",
                      [sys.executable, app / "tools/mario_anims_converter.py"],
                      [app / "tools/mario_anims_converter.py", app / "assets/anims"],
                      gen / "assets/mario_anim_data.c"),
            StdoutJob("Generate demo input data",
                      [sys.executable, app / "tools/demo_data_converter.py",
                       "assets/demo_data.json", *(f"-D{d}" for d in GAME_DEFINES)],
                      [app / "tools/demo_data_converter.py", app / "assets/demo_data.json",
                       app / "assets/demos"],
                      gen / "assets/demo_data.c"),
        ]

        # Textures: <name>.<format>.png -> <name>.<format>.inc.c
        for png in texture_pngs():
            fmt = png.split(".")[-2]
            out = gen / (png[:-len(".png")] + ".inc.c")
            jobs.append(CommandJob(f"texture {png}",
                                   [N64GRAPHICS, "-s", "u8", "-i", out, "-g", app / png, "-f", fmt],
                                   [app / png, N64GRAPHICS], [out]))

        # Skyboxes and the ending cake (split into tiles by skyconv)
        for name in skybox_names():
            png = app / f"textures/skyboxes/{name}.png"
            jobs.append(CommandJob(f"skybox {name}",
                                   [SKYCONV, "--type", "sky", "--split", png, gen / "bin"],
                                   [png, SKYCONV], [gen / f"bin/{name}_skybox.c"]))
        cake = app / "levels/ending/cake.png"
        jobs.append(CommandJob("cake texture",
                               [SKYCONV, "--type", "cake", "--split", cake, gen / "levels/ending"],
                               [cake, SKYCONV], [gen / "levels/ending/cake.inc.c"]))

        # Text
        jobs += [
            StdoutJob("Preprocess charmap", [*cpp, app / "charmap.txt"],
                      [app / "charmap.txt"], gen / "charmap.txt"),
            StdoutJob("Preprocess debug charmap", [*cpp, "-DCHARMAP_DEBUG", app / "charmap.txt"],
                      [app / "charmap.txt"], gen / "charmap.debug.txt"),
            TextconvJob("Encode menu strings", app / "charmap_menu.txt",
                        app / "include/text_menu_strings.h.in", gen / "include/text_menu_strings.h"),
            TextconvJob("Encode text strings", gen / "charmap.txt",
                        app / "include/text_strings.h.in", gen / "include/text_strings.h"),
            TextconvJob("Encode dialogs and courses", gen / "charmap.txt",
                        app / "text/define_text.inc.c", gen / f"text/{VERSION}/define_text.inc.c",
                        cpp_args=[f"-I{app / 'text' / VERSION}/"],
                        extra_inputs=[app / f"text/{VERSION}"]),
            TextconvJob("Encode debug text", gen / "charmap.debug.txt",
                        app / "text/debug_text.inc.c", gen / "text/debug_text.raw.inc.c",
                        cpp_args=[]),
        ]

        # Level header list for levels/scripts.c
        jobs.append(StdoutJob("Generate level headers",
                              [*cpp, "-I.", app / "levels/level_headers.h.in"],
                              [app / "levels/level_headers.h.in", app / "levels/level_defines.h"],
                              gen / "include/level_headers.h", transform=_include_lines))

        # Sound: samples -> .aifc, sequences -> .m64, then banks/sequences for this target
        samples_dir = gen / "sound/samples"
        aifcs = []
        for aiff in sound_samples():
            stem = gen / aiff[:-len(".aiff")]
            aifcs.append(stem.with_suffix(".aifc"))
            jobs.append(SampleJob(app / aiff, stem.with_suffix(".table"), aifcs[-1]))

        player_m64 = gen / "sound/sequences/00_sound_player.m64"
        jobs.append(SequenceAsmJob(app / "sound/sequences/00_sound_player.s", player_m64))

        sound = tgen / "sound"
        ctl, ctl_header = sound / "sound_data.ctl", sound / "ctl_header"
        tbl, tbl_header = sound / "sound_data.tbl", sound / "tbl_header"
        seq, seq_header, bank_sets = sound / "sequences.bin", sound / "sequences_header", sound / "bank_sets"
        jobs += [
            AssembleSoundJob("Assemble sound banks",
                             [samples_dir, app / "sound/sound_banks", ctl, ctl_header, tbl, tbl_header],
                             [app / "sound/sound_banks", *aifcs],
                             [ctl, ctl_header, tbl, tbl_header]),
            AssembleSoundJob("Assemble sequences",
                             ["--sequences", seq, seq_header, bank_sets,
                              app / "sound/sound_banks", app / "sound/sequences.json"],
                             [app / "sound/sound_banks", app / "sound/sequences.json",
                              app / "sound/sequences", player_m64],
                             [seq, seq_header, bank_sets],
                             sequence_globs=("sound/sequences/*.m64",
                                             f"sound/sequences/{VERSION}/*.m64",
                                             f"{GEN_DIR}/sound/sequences/*.m64")),
            BinToCJob(ctl, sound / "sound_data.ctl.inc.c"),
            BinToCJob(tbl, sound / "sound_data.tbl.inc.c"),
            BinToCJob(seq, sound / "sequences.bin.inc.c"),
            BinToCJob(bank_sets, sound / "bank_sets.inc.c"),
        ]

        return jobs
