#!/usr/bin/env python3
"""Download pinned offline tag databases using Python's standard library + curl.

No NovelAI API is contacted, no account token is used. Run in Linux/WSL.
Existing datasets are replaced only after full integrity + SQLite validation.
"""
from __future__ import annotations
import argparse
import contextlib
import datetime
import fcntl
import gzip
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
from urllib.parse import urlsplit

REFERENCE_REVISION = "cf416aca08bb1652f5188d9e99e3f589cadab99c"
REFERENCE = "https://github.com/Aaalice233/Aaalice_NAI_Launcher"
CATALOG = {
    "file": "tag_catalog.db", "size": 46792704,
    "sha256": "9b9693af5f6cfafda2ed8d85488b0a6c3741b0c589da935291b20dff439a2288",
    "url": REFERENCE + "/releases/download/autocomplete-data-tag-catalog-125148ac-v1/tag_catalog.db",
    "version": "125148ac88dc", "schema_version": "3",
    "release_tag": "autocomplete-data-tag-catalog-125148ac-v1",
    "reference_manifest": REFERENCE + "/blob/" + REFERENCE_REVISION + "/assets/databases/manifest.json",
    "required": {"tags": ["id", "name", "category", "post_count"],
                 "aliases": ["id", "tag_id", "alias"],
                 "tag_search": ["term", "search_key", "tag_id", "kind"],
                 "zh_translations": ["tag", "zh_cn", "mode"], "metadata": ["key", "value"]},
    "counts": {"tags": 221787, "aliases": 71504, "tag_search": 293291, "zh_translations": 517},
    "license": {"status": "unverified", "name": None,
        "note": "Catalog metadata records source CSV and translation hashes but no explicit data license. The reference application's MIT code license is not assumed to license all underlying datasets.",
        "upstream_repository": "https://github.com/willmiao/ComfyUI-Lora-Manager",
        "reference_code_license": REFERENCE + "/blob/" + REFERENCE_REVISION + "/LICENSE"},
}
DICTIONARY = {
    "file": "zh_dictionary.sqlite", "size": 22437888,
    "sha256": "cd7aa3fa9a2b6153b04a1bce88f98ab3381c20bdabb6348b5fbf1005dad00870",
    "url": "https://raw.githubusercontent.com/ffdkj/ffdkj-Danbooru_Tag-Chinese-English-Translation-Table/3049e201002a64702873d7f9f3cc7cb8c45ea325/tag.sqlite",
    "version": "3049e201002a64702873d7f9f3cc7cb8c45ea325",
    "git_blob_sha": "3d74447ca001cd2cb7ba59e30aec441614f24551",
    "reference_manifest": REFERENCE + "/blob/" + REFERENCE_REVISION + "/lib/core/autocomplete/zh_dictionary_download.dart#L18-L26",
    "required": {"tags": ["name", "category", "cn_name", "post_count"]},
    "counts": {"tags": 316346},
    "license": {"status": "unverified", "name": None,
        "note": "No explicit license is recorded in this SQLite database or in the reference pinned-source declaration. Do not infer MIT from the reference application.",
        "upstream_repository": "https://github.com/ffdkj/ffdkj-Danbooru_Tag-Chinese-English-Translation-Table"},
}
COOCCURRENCE = {
    "file": "cooccurrence.db", "size": 82505728,
    "sha256": "df5e58d94d00db9e000aa7a9962e0aaf9b1615a78985fdb11a6b1c203d103a50",
    "version": "2dadc5bfcbcc-v2", "schema_version": "2",
    "archive": {"file": "cooccurrence.db.gz", "size": 31804631,
        "sha256": "63c87b92e2ae7ff7206a5ecb0012a616284fec0795a77b9e3098d64cc21ee63a",
        "url": REFERENCE + "/releases/download/autocomplete-data-cooccurrence-2dadc5bf-v2/cooccurrence-v2.db.gz"},
    "release_tag": "autocomplete-data-cooccurrence-2dadc5bf-v2",
    "reference_manifest": REFERENCE + "/blob/" + REFERENCE_REVISION + "/assets/data/cooccurrence_data_pack_manifest.json",
    "required": {"tags": ["id", "name"], "edges": ["source_tag_id", "target_tag_id", "count"], "metadata": ["key", "value"]},
    "counts": {"tags": 31060, "edges": 6473918},
    "license": {"status": "declared_by_upstream_metadata", "name": "MIT",
        "url": "https://github.com/newtextdoc1111/danbooru-tag-csv/blob/2dadc5bfcbcc7f255e68e9003ed543fb1b97904f/LICENSE",
        "note": "MIT is explicitly declared in the reference manifest and this database's metadata; no broader licensing inference is made."},
}
DATASETS = (CATALOG, DICTIONARY, COOCCURRENCE)


def fingerprint(path: Path, spec: dict) -> None:
    """Raise on missing, nonregular, wrong-size or wrong-hash data."""
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"Missing/nonregular dataset: {path}")
    if path.stat().st_size != spec["size"]:
        raise ValueError(f"Size mismatch: {path.name}; expected {spec['size']}")
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    if digest.hexdigest() != spec["sha256"]:
        raise ValueError(f"SHA-256 mismatch: {path.name}")


def valid(path: Path, spec: dict) -> bool:
    try:
        fingerprint(path, spec)
        return True
    except (ValueError, OSError):
        return False


def identifier(name: str) -> str:
    return '"' + name.replace('"', '""') + '"'


def inspect_database(path: Path, spec: dict) -> dict:
    fingerprint(path, spec)
    with path.open("rb") as stream:
        if stream.read(16) != b"SQLite format 3\0":
            raise ValueError(f"Not SQLite: {path.name}")
    with contextlib.closing(sqlite3.connect(path.resolve().as_uri() + "?mode=ro&immutable=1", uri=True, timeout=5)) as db:
        db.execute("PRAGMA query_only=ON")
        check = [row[0] for row in db.execute("PRAGMA quick_check")]
        if check != ["ok"]:
            raise ValueError(f"SQLite quick_check failed: {path.name}: {check[:3]}")
        objects = {row[0]: {"type": row[1], "sql": row[2]} for row in db.execute(
            "SELECT name,type,sql FROM sqlite_master WHERE sql IS NOT NULL ORDER BY name")}
        tables = {}
        for table, required_columns in spec["required"].items():
            if table not in objects or objects[table]["type"] != "table":
                raise ValueError(f"Missing required table {table}: {path.name}")
            columns = [{"cid": c[0], "name": c[1], "type": c[2], "notnull": c[3], "default": c[4], "pk_position": c[5]}
                       for c in db.execute("PRAGMA table_info(" + identifier(table) + ")")]
            if not set(required_columns) <= {c["name"] for c in columns}:
                raise ValueError(f"Missing required columns in {table}: {path.name}")
            count = db.execute("SELECT count(*) FROM " + identifier(table)).fetchone()[0]
            if table in spec["counts"] and count != spec["counts"][table]:
                raise ValueError(f"Unexpected row count in {table}: {path.name}")
            tables[table] = {"sql": objects[table]["sql"], "columns": columns, "rows": count}
        metadata = dict(db.execute("SELECT key,value FROM metadata")) if "metadata" in tables else {}
        if "schema_version" in spec and metadata.get("schema_version") != spec["schema_version"]:
            raise ValueError(f"Wrong metadata schema_version: {path.name}")
        if metadata and metadata.get("data_version") != spec["version"]:
            raise ValueError(f"Wrong metadata data_version: {path.name}")
        if spec["file"] == "tag_catalog.db":
            if "using fts5" not in objects["tag_search"]["sql"].lower():
                raise ValueError("tag_search is not an FTS5 virtual table")
            # Exercise the actual FTS module, not only the virtual table declaration.
            db.execute("SELECT tag_id FROM tag_search WHERE tag_search MATCH ? LIMIT 1", ('"blue"*',)).fetchall()
            if db.execute("PRAGMA foreign_key_check").fetchone() is not None:
                raise ValueError("Catalog foreign_key_check failed")
            modes = dict(db.execute("SELECT mode,count(*) FROM zh_translations GROUP BY mode"))
            if set(modes) != {0, 1}:
                raise ValueError("Unexpected translation mode values")
        else:
            modes = None
        indexes = {name: record["sql"] for name, record in objects.items() if record["type"] == "index"}
        return {"quick_check": "ok", "tables": tables, "indexes": indexes, "metadata": metadata,
                **({"translation_modes": {"0": "missing/fallback", "1": "override/reviewed correction"},
                    "translation_mode_counts": modes} if modes is not None else {})}


@contextlib.contextmanager
def temporary_target(destination: Path):
    fd, name = tempfile.mkstemp(prefix="." + destination.name + ".", suffix=".part", dir=destination.parent)
    os.close(fd)
    temp = Path(name)
    try:
        yield temp
    finally:
        # This exact absolute file was created by mkstemp in our destination dir.
        if temp.parent.resolve() != destination.parent.resolve():
            raise RuntimeError("Unsafe temporary cleanup path")
        temp.unlink(missing_ok=True)


def sync_replace(temp: Path, destination: Path):
    with temp.open("rb") as stream:
        os.fsync(stream.fileno())
    os.replace(temp, destination)
    fd = os.open(destination.parent, os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def fetch(spec: dict, destination: Path, args, validator=None):
    print(f"Downloading {destination.name} ({spec['size']:,} bytes)", flush=True)
    environment = {k: v for k, v in os.environ.items()
                   if not k.upper().startswith("NAI_") and not k.lower().endswith("_proxy")}
    with temporary_target(destination) as temp:
        command = ["curl", "--disable", "--fail", "--location", "--silent", "--show-error",
                   "--proto", "=https", "--proto-redir", "=https", "--proxy", args.proxy,
                   "--noproxy", "", "--retry", str(args.retries), "--retry-delay", "2",
                   "--retry-all-errors", "--connect-timeout", "20", "--max-time", str(args.timeout),
                   "--max-filesize", str(spec["size"]), "--user-agent", "nai-tui-offline-data/1.0",
                   "--output", str(temp), spec["url"]]
        subprocess.run(command, check=True, env=environment, stdin=subprocess.DEVNULL,
                       timeout=(args.retries + 1) * (args.timeout + 25) + 60)
        fingerprint(temp, spec)
        if validator is not None:
            validator(temp, spec)
        sync_replace(temp, destination)


def unpack(archive: Path, destination: Path, spec: dict):
    print(f"Decompressing {destination.name}", flush=True)
    with temporary_target(destination) as temp:
        size = 0
        with gzip.open(archive, "rb") as source, temp.open("wb") as output:
            while chunk := source.read(1024 * 1024):
                size += len(chunk)
                if size > spec["size"]:
                    raise ValueError("Expanded archive exceeds pinned database size")
                output.write(chunk)
        inspect_database(temp, spec)
        sync_replace(temp, destination)


def atomic_json(destination: Path, value):
    with temporary_target(destination) as temp:
        temp.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
        sync_replace(temp, destination)


def run(args):
    directory = args.data_dir.expanduser().resolve()
    if args.verify_only:
        if not directory.is_dir():
            raise ValueError(f"Missing data directory: {directory}")
        lock = contextlib.nullcontext()
    else:
        directory.mkdir(parents=True, exist_ok=True)
        lock = (directory / ".download.lock").open("a+b")
    with lock as stream:
        if stream is not None:
            fcntl.flock(stream.fileno(), fcntl.LOCK_EX)
        verification = {}
        for spec in DATASETS:
            path = directory / spec["file"]
            if "archive" in spec:
                archive_spec = spec["archive"]
                archive_path = directory / archive_spec["file"]
                if not valid(archive_path, archive_spec):
                    if args.verify_only:
                        fingerprint(archive_path, archive_spec)
                    fetch(archive_spec, archive_path, args)
                else:
                    print(f"Cached archive verified: {archive_path.name}", flush=True)
                if not valid(path, spec):
                    if args.verify_only:
                        fingerprint(path, spec)
                    unpack(archive_path, path, spec)
            elif not valid(path, spec):
                if args.verify_only:
                    fingerprint(path, spec)
                fetch(spec, path, args, validator=inspect_database)
            else:
                print(f"Cached database verified: {path.name}", flush=True)
            verification[spec["file"]] = inspect_database(path, spec)
        manifest = {
            "manifest_version": 1, "reference_repository": REFERENCE,
            "reference_revision": REFERENCE_REVISION,
            "verified_at_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
            "datasets": [{**spec, "verification": verification[spec["file"]]} for spec in DATASETS],
            "security": {"novelai_credentials_used": False, "downloads": "Pinned HTTPS URLs only; explicit proxy; curl configuration disabled; NAI_* and proxy environment variables stripped.",
                         "validation": "Exact size + SHA256 + SQLite header + readonly quick_check + required schema/counts/metadata; bounded gzip expansion; atomic replacement."},
        }
        if not args.verify_only:
            atomic_json(directory / "manifest.json", manifest)
            atomic_json(directory / "schema_report.json", verification)
        if args.inspect:
            print(json.dumps(verification, ensure_ascii=False, indent=2))
        print("All 3 offline databases and the compressed archive verified.", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data-dir", type=Path, default=Path(__file__).resolve().parent.parent / ".Data" / "data")
    parser.add_argument("--proxy", default="http://127.0.0.1:7890", help="Explicit HTTP/SOCKS proxy; empty string means direct")
    parser.add_argument("--retries", type=int, default=3, help="Additional curl transfer retries (0..10)")
    parser.add_argument("--timeout", type=int, default=300, help="Per-transfer timeout seconds (1..1800)")
    parser.add_argument("--verify-only", action="store_true", help="Do not download, decompress or write manifests; fail if anything is missing/corrupt")
    parser.add_argument("--inspect", action="store_true", help="Print validated schema, counts, indexes and provenance metadata")
    args = parser.parse_args()
    if not 0 <= args.retries <= 10 or not 1 <= args.timeout <= 1800:
        parser.error("--retries must be 0..10; --timeout must be 1..1800")
    if args.proxy and urlsplit(args.proxy).scheme not in {"http", "https", "socks4", "socks4a", "socks5", "socks5h"}:
        parser.error("Unsupported proxy URL scheme")
    try:
        run(args)
    except (OSError, ValueError, sqlite3.Error, subprocess.SubprocessError, EOFError) as error:
        print(f"Offline data error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
