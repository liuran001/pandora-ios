#!/usr/bin/env python3
"""Differential tests for fpdec.c against EthanArbuckle/fairplay-decrypt.

Self-test builds synthetic SINF/SUPF/Mach-O inputs independently in Python, so
no device, account, proprietary asset or pre-existing test fixture is needed.
The ipa subcommand additionally compares every encrypted arm64 binary in a
real authorized IPA against the independent Python decryptor.

Example:
  python3 workbench/fairplay_differential.py self-test \
      --oracle-repo /path/to/fairplay-decrypt --sanitize
  python3 workbench/fairplay_differential.py ipa authorized.ipa \
      --credential credential.bin --oracle-repo /path/to/fairplay-decrypt
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from zipfile import ZipFile

from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes

ROOT = Path(__file__).resolve().parents[1]
ORACLE_C = ROOT / "workbench" / "fairplay_differential_oracle.c"
FPDEC_C = ROOT / "components" / "apple-id" / "src" / "fpdec.c"
PAGE_SIZE = 4096
ARM64 = 0x0100000C


def load_python_oracle(repo: Path):
    core_path = repo / "core.py"
    if not core_path.is_file():
        raise FileNotFoundError(f"fairplay-decrypt core.py not found: {core_path}")
    spec = importlib.util.spec_from_file_location("fairplay_decrypt_core", core_path)
    if spec is None or spec.loader is None:
        raise ImportError(f"unable to load {core_path}")
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def build_c_oracle(directory: Path, cc: str, sanitize: bool) -> Path:
    output = directory / "fairplay_differential_oracle"
    command = [
        cc,
        "-std=c11",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-O1",
        "-g",
        "-DFUXI_FPDEC_LIBRARY_ONLY",
    ]
    if sanitize:
        command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
    command += [str(ORACLE_C), str(FPDEC_C), "-o", str(output)]
    subprocess.run(command, check=True)
    return output


def run(command: list[str], *, ok: bool = True) -> subprocess.CompletedProcess:
    env = os.environ.copy()
    env.setdefault("ASAN_OPTIONS", "detect_leaks=1:halt_on_error=1")
    env.setdefault("UBSAN_OPTIONS", "halt_on_error=1:print_stacktrace=1")
    result = subprocess.run(command, text=True, capture_output=True, env=env)
    if ok and result.returncode != 0:
        raise AssertionError(
            f"command failed ({result.returncode}): {' '.join(command)}\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    if not ok and result.returncode == 0:
        raise AssertionError(f"command unexpectedly succeeded: {' '.join(command)}")
    return result


def atom(kind: bytes, payload: bytes) -> bytes:
    return struct.pack(">I", len(payload) + 8) + kind + payload


def synthetic_sinf(core, credential: bytes, work: bytes, iviv: bytes) -> bytes:
    name = b"Synthetic App\0" + bytes(256 - len(b"Synthetic App\0"))
    rights = bytes(range(80))
    clear_inner = b"".join(
        (
            atom(b"key ", work),
            atom(b"iviv", iviv),
            atom(b"tmpr", bytes(16)),
            atom(b"righ", rights),
            atom(b"name", name),
        )
    )
    clear = b"itun" + bytes(12) + clear_inner
    assert len(clear) == 440 and clear[-8:] == bytes(8)
    iv = hashlib.md5(name.split(b"\0", 1)[0] + iviv).digest()
    model_key = core._xor(credential, b"0" * 16)
    encryptor = Cipher(algorithms.AES(model_key), modes.CBC(iv)).encryptor()
    private = encryptor.update(clear[:432]) + encryptor.finalize() + clear[432:]
    assert len(private) == 440
    fields = b"".join(
        (
            atom(b"user", bytes(4)),
            atom(b"key ", bytes(4)),
            atom(b"iviv", iviv),
            atom(b"righ", rights),
            atom(b"name", name),
            atom(b"priv", private),
        )
    )
    return atom(b"sinf", atom(b"schi", fields))


def synthetic_supf(variant: int, records: list[bytes]) -> bytes:
    assert variant in (3, 5)
    arch_header_size = 32 if variant == 3 else 12
    arch_length = arch_header_size + 32 * len(records)
    arch = struct.pack(">III", arch_length, ARM64, 0)
    if variant == 3:
        arch += bytes(20)  # all-zero signature means "not supplied"
    arch += struct.pack(">I", len(records)) + b"".join(records)
    prefix = bytes((variant,)) + (b"507" if variant == 3 else b"510")
    return prefix + struct.pack(">I", len(arch) + 4) + struct.pack(">I", 1) + arch


def synthetic_case(core, variant: int, page_count: int):
    credential = bytes(range(16, 32))
    work = bytes.fromhex("deadbeef0123456789abcdeffedcba98")
    iviv = bytes.fromhex("00112233445566778899aabbccddeeff")
    sinf = synthetic_sinf(core, credential, work, iviv)
    assert core.derive_work16(credential, sinf) == work

    plaintext_pages = []
    records = []
    ciphertext_pages = []
    for page in range(page_count):
        plaintext = hashlib.sha256(f"page-{page}".encode()).digest()
        plaintext = (plaintext * (PAGE_SIZE // len(plaintext)))[:PAGE_SIZE]
        wrapped = hashlib.sha256(f"wrapped-{page}".encode()).digest()[:16]
        page_iv = hashlib.sha256(f"iv-{page}".encode()).digest()[:16]
        absolute_index = 1 + page
        page_key = core.derive_page_key(wrapped, absolute_index, work)
        encryptor = Cipher(algorithms.AES(page_key), modes.CBC(page_iv)).encryptor()
        ciphertext = encryptor.update(plaintext) + encryptor.finalize()
        plaintext_pages.append(plaintext)
        records.append(wrapped + page_iv)
        ciphertext_pages.append(ciphertext)

    cryptoff = PAGE_SIZE
    cryptsize = page_count * PAGE_SIZE
    header = struct.pack(
        "<IiiIIIII", 0xFEEDFACF, ARM64, 0, 2, 1, 24, 0, 0
    )
    encryption = struct.pack("<IIIIII", 0x2C, 24, cryptoff, cryptsize, 1, 0)
    source = header + encryption
    source += bytes(cryptoff - len(source)) + b"".join(ciphertext_pages)
    supf = synthetic_supf(variant, records)
    return source, sinf, supf, credential


def parse_lines(text: str) -> dict[str, list[str]]:
    result: dict[str, list[str]] = {}
    for line in text.splitlines():
        key, separator, value = line.partition("=")
        if not separator:
            raise AssertionError(f"invalid oracle output line: {line!r}")
        result.setdefault(key, []).append(value)
    return result


def compare_case(
    core, oracle: Path, directory: Path, name: str, source: bytes, sinf: bytes,
    supf: bytes, credential: bytes,
) -> int:
    expected, expected_pages = core.decrypt_binary(source, sinf, supf, credential)
    infos = core.arm64_encryption_infos(source)
    case_dir = directory / name
    case_dir.mkdir()
    paths = {
        "macho": source,
        "sinf": sinf,
        "supf": supf,
        "credential": credential,
    }
    for suffix, data in paths.items():
        (case_dir / suffix).write_bytes(data)
    output = case_dir / "decrypted.bin"
    result = run(
        [
            str(oracle), "decrypt", str(case_dir / "macho"),
            str(case_dir / "sinf"), str(case_dir / "supf"),
            str(case_dir / "credential"), str(output),
        ]
    )
    lines = parse_lines(result.stdout)
    assert int(lines["pages"][0]) == expected_pages, (name, lines)
    assert lines["crypt"] == [
        f"{index}:{info.cryptoff}:{info.cryptsize}:1"
        for index, info in enumerate(infos)
    ], (name, lines)
    assert lines["clear"] == [f"{index}:0" for index in range(len(infos))]
    actual = output.read_bytes()
    assert actual == expected, (
        f"{name}: C/Python plaintext mismatch; "
        f"C sha256={hashlib.sha256(actual).hexdigest()}, "
        f"Python sha256={hashlib.sha256(expected).hexdigest()}"
    )
    print(
        f"PASS {name}: pages={expected_pages} "
        f"sha256={hashlib.sha256(actual).hexdigest()}"
    )
    return expected_pages


def self_test(core, oracle: Path, directory: Path):
    work = bytes.fromhex("deadbeef0123456789abcdeffedcba98")
    for index, page_offset in enumerate((0, 0x1000, 0x7000, 0xFFFF000)):
        wrapped = hashlib.sha256(f"key-{index}".encode()).digest()[:16]
        result = run(
            [str(oracle), "key", wrapped.hex(), str(page_offset), work.hex()]
        )
        actual = result.stdout.strip()
        expected = core.derive_page_key(wrapped, page_offset // PAGE_SIZE, work).hex()
        assert actual == expected, (page_offset, actual, expected)
        print(f"PASS page-key offset={page_offset:#x} key={actual}")

    total_pages = 0
    for variant, pages in ((3, 1), (5, 2)):
        case = synthetic_case(core, variant, pages)
        total_pages += compare_case(
            core, oracle, directory, f"synthetic-v{variant}", *case
        )

    source, sinf, supf, credential = synthetic_case(core, 5, 1)
    damaged = bytearray(sinf)
    # Flip ciphertext at the start of priv, corrupting the "itun" header.
    damaged[damaged.index(b"priv") + 4] ^= 1
    expected_error = False
    try:
        core.decrypt_binary(source, bytes(damaged), supf, credential)
    except ValueError:
        expected_error = True
    assert expected_error, "Python oracle accepted damaged SINF private record"
    case_dir = directory / "damaged-sinf"
    case_dir.mkdir()
    (case_dir / "macho").write_bytes(source)
    (case_dir / "sinf").write_bytes(damaged)
    (case_dir / "supf").write_bytes(supf)
    (case_dir / "credential").write_bytes(credential)
    run(
        [
            str(oracle), "decrypt", str(case_dir / "macho"),
            str(case_dir / "sinf"), str(case_dir / "supf"),
            str(case_dir / "credential"), str(case_dir / "out"),
        ],
        ok=False,
    )
    print("PASS damaged-sinf: both implementations reject credential/SINF mismatch")
    print(f"PASS self-test: 4 page keys, {total_pages} decrypted pages, 1 error path")


def ipa_plan(core, archive: ZipFile, supf_path: str):
    names = set(archive.namelist())
    bundle, filename = supf_path.rsplit("/SC_Info/", 1)
    stem = filename.removesuffix(".v5.supf").removesuffix(".supf")
    binary_path = f"{bundle}/{stem}"
    sinf_path = f"{bundle}/SC_Info/{stem}.sinf"
    if filename.endswith(".v5.supf") and f"{bundle}/SC_Info/{stem}.v4.sinf" in names:
        sinf_path = f"{bundle}/SC_Info/{stem}.v4.sinf"
    if sinf_path not in names and filename.endswith(".v5.supf"):
        sinf_path = f"{bundle}/SC_Info/{stem}.sinf"
    source = archive.read(binary_path)
    if not core.arm64_encryption_infos(source):
        return None
    if sinf_path not in names:
        parts = bundle.split("/")
        for index in range(len(parts), 0, -1):
            prefix = "/".join(parts[:index])
            if prefix.endswith(".app"):
                candidate = f"{prefix}/SC_Info/{Path(prefix).stem}.sinf"
                if candidate in names:
                    sinf_path = candidate
                    break
    return binary_path, source, archive.read(sinf_path), archive.read(supf_path)


def compare_ipa(core, args: argparse.Namespace):
    credential = args.credential.read_bytes()
    if len(credential) != 16:
        raise ValueError("credential must contain exactly 16 bytes")
    with tempfile.TemporaryDirectory(prefix="fairplay-ipa-diff-") as temp:
        directory = Path(temp)
        output_ipa = directory / "python-decrypted.ipa"
        run(
            [
                sys.executable, str(args.oracle_repo / "decrypt.py"),
                str(args.ipa), str(output_ipa), "--credential", str(args.credential),
            ]
        )
        oracle = build_c_oracle(directory, args.cc, args.sanitize)
        total_pages = 0
        with ZipFile(args.ipa) as source_ipa, ZipFile(output_ipa) as expected_ipa:
            names = set(source_ipa.namelist())
            by_binary = {}
            for name in sorted(names):
                if name.endswith(".v5.supf"):
                    by_binary[name.removesuffix(".v5.supf")] = name
                elif name.endswith(".supf"):
                    by_binary.setdefault(name.removesuffix(".supf"), name)
            for supf_path in sorted(by_binary.values()):
                plan = ipa_plan(core, source_ipa, supf_path)
                if plan is None:
                    continue
                binary_path, source, sinf, supf = plan
                case_name = f"binary-{total_pages + 1}"
                total_pages += compare_case(
                    core, oracle, directory,
                    case_name, source, sinf, supf, credential,
                )
                c_hash = hashlib.sha256((directory / case_name / "decrypted.bin").read_bytes()).hexdigest()
                expected_hash = hashlib.sha256(expected_ipa.read(binary_path)).hexdigest()
                assert c_hash == expected_hash, binary_path
        if total_pages == 0:
            raise AssertionError("no encrypted arm64 binaries found in IPA")
        print(f"PASS IPA: {total_pages} pages across all encrypted arm64 binaries")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("self-test", "ipa"))
    parser.add_argument("ipa", nargs="?", type=Path)
    parser.add_argument("--credential", type=Path)
    parser.add_argument("--oracle-repo", required=True, type=Path)
    parser.add_argument("--cc", default=os.environ.get("CC", "cc"))
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    core = load_python_oracle(args.oracle_repo)
    if args.mode == "ipa":
        if args.ipa is None or args.credential is None:
            parser.error("ipa mode requires IPA and --credential")
        compare_ipa(core, args)
        return
    with tempfile.TemporaryDirectory(prefix="fairplay-self-test-") as temp:
        directory = Path(temp)
        oracle = build_c_oracle(directory, args.cc, args.sanitize)
        self_test(core, oracle, directory)


if __name__ == "__main__":
    main()
