#!/usr/bin/env python3
"""Host-runnable JSON Schema (Draft 2020-12) validator for epaper-news-reader.

Uses `jsonschema` (Draft202012Validator) if installed, and always provides a
zero-dependency Python 3.12 stdlib validator covering all keywords used in this
repository's schemas.

Usage:
  # Run full built-in test suite (valid examples, invariants, negative cases):
  python3 schemas/validate_schemas.py

  # Validate an arbitrary JSON file against a schema:
  python3 schemas/validate_schemas.py --schema schemas/digest_latest.schema.json path/to/file.json
"""

from __future__ import annotations

import argparse
import copy
from datetime import datetime
import json
from pathlib import Path
import re
import sys
from typing import Any
from urllib.parse import urlparse

try:
    import jsonschema  # type: ignore
    from jsonschema import Draft202012Validator, FormatChecker  # type: ignore

    HAS_JSONSCHEMA = True
except ImportError:
    HAS_JSONSCHEMA = False


SCHEMAS_DIR = Path(__file__).resolve().parent
EXAMPLES_DIR = SCHEMAS_DIR / "examples"

EXPECTED_DRAFT = "https://json-schema.org/draft/2020-12/schema"


def _is_rfc3339_datetime(value: str) -> bool:
    if "T" not in value and "t" not in value:
        return False
    # Require explicit timezone ('Z' or +/-HH:MM)
    if not re.search(r"(Z|[+-][0-9]{2}:[0-9]{2})$", value):
        return False
    try:
        datetime.fromisoformat(value.replace("Z", "+00:00"))
        return True
    except ValueError:
        return False


def _is_uri(value: str) -> bool:
    parsed = urlparse(value)
    return bool(parsed.scheme and parsed.netloc)


def _check_type(value: Any, expected: str | list[str]) -> bool:
    types = expected if isinstance(expected, list) else [expected]
    for t in types:
        if t == "null" and value is None:
            return True
        if t == "boolean" and isinstance(value, bool):
            return True
        if t == "integer" and isinstance(value, int) and not isinstance(value, bool):
            return True
        if t == "number" and isinstance(value, (int, float)) and not isinstance(value, bool):
            return True
        if t == "string" and isinstance(value, str):
            return True
        if t == "array" and isinstance(value, list):
            return True
        if t == "object" and isinstance(value, dict):
            return True
    return False


def validate_stdlib(instance: Any, schema: dict[str, Any], path: str = "$") -> list[str]:
    """Pure-stdlib Draft 2020-12 subset validator."""
    errors: list[str] = []

    if "type" in schema and not _check_type(instance, schema["type"]):
        errors.append(f"{path}: expected type {schema['type']}, got {type(instance).__name__}")
        return errors

    if "const" in schema:
        if instance != schema["const"] or type(instance) is not type(schema["const"]):
            errors.append(f"{path}: expected const {schema['const']!r}, got {instance!r}")

    if "enum" in schema:
        matched = any(
            instance == opt and type(instance) is type(opt) for opt in schema["enum"]
        )
        if not matched:
            errors.append(f"{path}: value {instance!r} not in enum {schema['enum']!r}")

    if isinstance(instance, str):
        if "minLength" in schema and len(instance) < schema["minLength"]:
            errors.append(f"{path}: string length {len(instance)} < minLength {schema['minLength']}")
        if "maxLength" in schema and len(instance) > schema["maxLength"]:
            errors.append(f"{path}: string length {len(instance)} > maxLength {schema['maxLength']}")
        if "pattern" in schema and re.search(schema["pattern"], instance) is None:
            errors.append(f"{path}: string {instance!r} does not match pattern {schema['pattern']!r}")
        if "format" in schema:
            fmt = schema["format"]
            if fmt == "date-time" and not _is_rfc3339_datetime(instance):
                errors.append(f"{path}: invalid RFC 3339 date-time {instance!r}")
            elif fmt == "uri" and not _is_uri(instance):
                errors.append(f"{path}: invalid URI {instance!r}")

    if isinstance(instance, (int, float)) and not isinstance(instance, bool):
        if "minimum" in schema and instance < schema["minimum"]:
            errors.append(f"{path}: value {instance} < minimum {schema['minimum']}")
        if "maximum" in schema and instance > schema["maximum"]:
            errors.append(f"{path}: value {instance} > maximum {schema['maximum']}")

    if isinstance(instance, list):
        if "minItems" in schema and len(instance) < schema["minItems"]:
            errors.append(f"{path}: array length {len(instance)} < minItems {schema['minItems']}")
        if "maxItems" in schema and len(instance) > schema["maxItems"]:
            errors.append(f"{path}: array length {len(instance)} > maxItems {schema['maxItems']}")
        if schema.get("uniqueItems"):
            seen: list[str] = []
            for idx, item in enumerate(instance):
                key = json.dumps(item, sort_keys=True)
                if key in seen:
                    errors.append(f"{path}[{idx}]: duplicate item {item!r} violates uniqueItems")
                else:
                    seen.append(key)
        if "items" in schema and isinstance(schema["items"], dict):
            for idx, item in enumerate(instance):
                errors.extend(validate_stdlib(item, schema["items"], f"{path}[{idx}]"))

    if isinstance(instance, dict):
        for req in schema.get("required", []):
            if req not in instance:
                errors.append(f"{path}: missing required property {req!r}")
        props = schema.get("properties", {})
        additional = schema.get("additionalProperties", True)
        for key, val in instance.items():
            if key in props:
                errors.extend(validate_stdlib(val, props[key], f"{path}.{key}"))
            elif additional is False:
                errors.append(f"{path}: unexpected additional property {key!r}")
            elif isinstance(additional, dict):
                errors.extend(validate_stdlib(val, additional, f"{path}.{key}"))

    return errors


def validate_instance(instance: Any, schema: dict[str, Any]) -> list[str]:
    """Validate an instance using jsonschema (if installed) and stdlib validator."""
    errors = validate_stdlib(instance, schema)
    if HAS_JSONSCHEMA:
        validator = Draft202012Validator(schema, format_checker=FormatChecker())
        js_errors = [
            f"jsonschema({list(e.absolute_path)}): {e.message}"
            for e in validator.iter_errors(instance)
        ]
        if js_errors and not errors:
            errors.extend(js_errors)
    return errors


def load_json(path: Path) -> Any:
    with path.open("r", encoding="utf-8") as fh:
        return json.load(fh)


def run_self_tests() -> int:
    """Run positive, cross-file invariant, and negative validation tests."""
    pairs = [
        ("digest_latest.schema.json", "digest_latest.example.json"),
        ("device_state.schema.json", "device_state.example.json"),
        ("topics_watch.schema.json", "topics_watch.example.json"),
    ]

    schemas: dict[str, dict[str, Any]] = {}
    examples: dict[str, dict[str, Any]] = {}
    failures: list[str] = []

    engine = "jsonschema + stdlib" if HAS_JSONSCHEMA else "stdlib (Draft 2020-12 subset)"
    print(f"[validate_schemas] Engine: {engine}")

    # 1. Validate schemas and positive examples
    for schema_name, example_name in pairs:
        schema_path = SCHEMAS_DIR / schema_name
        example_path = EXAMPLES_DIR / example_name
        schema = load_json(schema_path)
        example = load_json(example_path)
        schemas[schema_name] = schema
        examples[example_name] = example

        if schema.get("$schema") != EXPECTED_DRAFT:
            failures.append(f"{schema_name}: $schema must be {EXPECTED_DRAFT}")
        if HAS_JSONSCHEMA:
            Draft202012Validator.check_schema(schema)

        errs = validate_instance(example, schema)
        if errs:
            failures.append(f"VALID example {example_name} failed: {errs}")
        else:
            print(f"  PASS valid: {example_name} against {schema_name}")

    # 2. Cross-file example invariants
    digest = examples["digest_latest.example.json"]
    state = examples["device_state.example.json"]
    topics = examples["topics_watch.example.json"]

    article_ids = {a["id"] for a in digest["articles"]}
    if state["edition"] != digest["edition"]:
        failures.append("Invariant: device_state.edition != digest_latest.edition")
    if not set(state["starred_ids"]).issubset(article_ids):
        failures.append("Invariant: device_state.starred_ids contains unknown article ID")
    expected_categories = {"physics", "maker", "yokohama", "ai_google", "watch"}
    found_categories = {art.get("category") for art in digest["articles"]}
    if found_categories != expected_categories:
        failures.append(
            f"Invariant: digest_latest.example.json categories {sorted(found_categories)} != {sorted(expected_categories)}"
        )
    for art in digest["articles"]:
        if art["edition"] != digest["edition"]:
            failures.append(f"Invariant: article {art['id']} edition mismatch")
    active_count = sum(1 for t in topics["topics"] if t["status"] == "active")
    if active_count > topics["max_active_topics"]:
        failures.append("Invariant: active topics exceed max_active_topics")
    for t in topics["topics"]:
        if t["status"] == "removed":
            if t["weight"] != 0.0 or t["source_article_ids"] or t["removed_at"] is None:
                failures.append(f"Invariant: removed topic {t['topic']!r} not zeroed cleanly")
    print("  PASS cross-file example invariants")

    # 3. Negative test cases (each MUST fail validation)
    negative_cases: list[tuple[str, str, dict[str, Any]]] = []

    # digest_latest negative cases
    d_img = copy.deepcopy(digest)
    d_img["articles"][0]["image_url"] = "https://example.com/pic.png"
    negative_cases.append(("digest_latest.schema.json", "reject image_url (no images)", d_img))

    d_empty_p = copy.deepcopy(digest)
    d_empty_p["articles"][0]["paragraphs"] = []
    negative_cases.append(("digest_latest.schema.json", "reject empty paragraphs", d_empty_p))

    d_bad_chan = copy.deepcopy(digest)
    d_bad_chan["articles"][0]["channel"] = "video_feed"
    negative_cases.append(("digest_latest.schema.json", "reject unknown channel", d_bad_chan))

    d_bad_cat = copy.deepcopy(digest)
    d_bad_cat["articles"][0]["category"] = "sports"
    negative_cases.append(("digest_latest.schema.json", "reject invalid category", d_bad_cat))

    d_missing_cat = copy.deepcopy(digest)
    del d_missing_cat["articles"][0]["category"]
    negative_cases.append(("digest_latest.schema.json", "reject missing category", d_missing_cat))

    d_bad_ver = copy.deepcopy(digest)
    d_bad_ver["schema_version"] = 2
    negative_cases.append(("digest_latest.schema.json", "reject unsupported schema_version", d_bad_ver))

    # device_state negative cases
    s_orient = copy.deepcopy(state)
    s_orient["pref_orient"] = "upside_down"
    negative_cases.append(("device_state.schema.json", "reject invalid pref_orient", s_orient))

    s_font = copy.deepcopy(state)
    s_font["pref_font_scale"] = 3
    negative_cases.append(("device_state.schema.json", "reject pref_font_scale outside {1,2}", s_font))

    s_dup = copy.deepcopy(state)
    s_dup["starred_ids"] = ["20261223-phys-001", "20261223-phys-001"]
    negative_cases.append(("device_state.schema.json", "reject duplicate starred_ids", s_dup))

    s_neg_rev = copy.deepcopy(state)
    s_neg_rev["device_revision"] = -1
    negative_cases.append(("device_state.schema.json", "reject negative device_revision", s_neg_rev))

    # topics_watch negative cases
    t_status = copy.deepcopy(topics)
    t_status["topics"][0]["status"] = "pinned"
    negative_cases.append(("topics_watch.schema.json", "reject invalid topic status", t_status))

    t_weight = copy.deepcopy(topics)
    t_weight["topics"][0]["weight"] = 1.5
    negative_cases.append(("topics_watch.schema.json", "reject weight > 1.0", t_weight))

    t_cap = copy.deepcopy(topics)
    t_cap["max_active_topics"] = 0
    negative_cases.append(("topics_watch.schema.json", "reject max_active_topics == 0", t_cap))

    t_missing = copy.deepcopy(topics)
    del t_missing["topics"][0]["source_article_ids"]
    negative_cases.append(("topics_watch.schema.json", "reject missing source_article_ids", t_missing))

    for schema_name, label, payload in negative_cases:
        errs = validate_instance(payload, schemas[schema_name])
        if not errs:
            failures.append(f"NEGATIVE case '{label}' unexpectedly passed {schema_name}")
        else:
            print(f"  PASS negative: {label}")

    if failures:
        print("\nFAILURES:", file=sys.stderr)
        for f in failures:
            print(f"  - {f}", file=sys.stderr)
        return 1

    print(f"\nAll schema validation tests passed ({len(pairs)} valid + {len(negative_cases)} negative + invariants).")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Validate JSON files against Draft 2020-12 schemas.")
    parser.add_argument("--schema", type=Path, help="Path to JSON Schema file")
    parser.add_argument("target", nargs="?", type=Path, help="Path to JSON file to validate")
    args = parser.parse_args()

    if args.schema and args.target:
        schema = load_json(args.schema)
        instance = load_json(args.target)
        errs = validate_instance(instance, schema)
        if errs:
            for e in errs:
                print(f"ERROR: {e}", file=sys.stderr)
            return 1
        print(f"OK: {args.target} is valid against {args.schema}")
        return 0
    if args.schema or args.target:
        parser.error("Provide both --schema and target JSON file, or neither to run the test suite.")

    return run_self_tests()


if __name__ == "__main__":
    raise SystemExit(main())
