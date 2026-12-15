#!/usr/bin/env python3
"""OpenAPI contract and live integration tests for PUT /configuration/{uuid} allowEmptyConfiguration.

Usage:
  1. OpenAPI documentation check only (no running server required):
       python3 test_scripts/test_allow_empty_configuration.py -v

  2. Live OWPROV integration tests (requires a running owprov + owsec instance):
       OWPROV_URL=https://localhost:16005/api/v1 \\
       OWSEC_URL=https://localhost:16001/api/v1 \\
       OWSEC_USERNAME=<admin-email> \\
       OWSEC_PASSWORD=<password> \\
       OWPROV_REQUIRE_LIVE=1 \\
       python3 test_scripts/test_allow_empty_configuration.py -v

     Alternatively, pass a pre-obtained bearer token via OWPROV_TOKEN=<token>.
"""

import json
import os
import pathlib
import re
import ssl
import unittest
import uuid
from urllib import error, request


REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
OPENAPI_PATH = REPO_ROOT / "openapi" / "owprov.yaml"


def _ssl_context():
    if os.environ.get("OWPROV_INSECURE", "1").lower() in ("1", "true", "yes"):
        return ssl._create_unverified_context()
    return ssl.create_default_context()


def _http_json(method, url, body=None, token=None):
    headers = {"Accept": "application/json"}
    data = None
    if body is not None:
        headers["Content-Type"] = "application/json"
        data = json.dumps(body).encode("utf-8")
    if token:
        headers["Authorization"] = f"Bearer {token}"

    req = request.Request(url, data=data, headers=headers, method=method)
    ctx = _ssl_context()
    try:
        with request.urlopen(req, context=ctx, timeout=15) as resp:
            raw = resp.read().decode("utf-8")
            return resp.status, json.loads(raw) if raw else {}
    except error.HTTPError as exc:
        raw = exc.read().decode("utf-8")
        try:
            parsed = json.loads(raw) if raw else {}
        except json.JSONDecodeError:
            parsed = {"raw": raw}
        return exc.code, parsed


def _obtain_token():
    token = os.environ.get("OWPROV_TOKEN", "").strip()
    if token:
        return token

    username = os.environ.get("OWSEC_USERNAME", "").strip()
    password = os.environ.get("OWSEC_PASSWORD", "").strip()
    if not username or not password:
        return None

    owsec_url = os.environ.get("OWSEC_URL", "https://localhost:16001/api/v1").rstrip("/")
    status, data = _http_json(
        "POST",
        f"{owsec_url}/oauth2",
        {"userId": username, "password": password},
    )
    if status != 200 or not data.get("access_token"):
        raise RuntimeError(f"Failed to authenticate with OWSEC ({status}): {data}")
    return data["access_token"]


def _normalize_sections(sections):
    normalized = []
    for section in sections:
        cfg = section.get("configuration", {})
        if isinstance(cfg, str):
            cfg = json.loads(cfg) if cfg else {}
        normalized.append(
            {
                "name": section.get("name", ""),
                "description": section.get("description", ""),
                "weight": section.get("weight", 0),
                "configuration": cfg,
            }
        )
    return normalized


class OpenApiAllowEmptyConfigurationTests(unittest.TestCase):
    def test_openapi_documents_allow_empty_configuration_on_put_only(self):
        spec = OPENAPI_PATH.read_text(encoding="utf-8")
        put_section_match = re.search(
            r"operationId:\s*modifyConfiguration\b.*?(?=^\s{4}delete:)",
            spec,
            flags=re.DOTALL | re.MULTILINE,
        )
        self.assertIsNotNone(put_section_match, "modifyConfiguration PUT operation not found in openapi/owprov.yaml")
        put_section = put_section_match.group(0)
        self.assertIn("name: allowEmptyConfiguration", put_section)
        self.assertIn("type: boolean", put_section)
        self.assertIn("default: false", put_section)
        self.assertIn("required: false", put_section)

        post_section_match = re.search(
            r"operationId:\s*createConfiguration\b.*?(?=^\s{4}put:)",
            spec,
            flags=re.DOTALL | re.MULTILINE,
        )
        self.assertIsNotNone(post_section_match, "createConfiguration POST operation not found in openapi/owprov.yaml")
        self.assertNotIn("allowEmptyConfiguration", post_section_match.group(0))


class LiveAllowEmptyConfigurationTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.owprov_url = os.environ.get("OWPROV_URL", "https://localhost:16005/api/v1").rstrip("/")
        cls.token = _obtain_token()
        if not cls.token:
            msg = (
                "Live OWPROV integration tests skipped: set OWPROV_TOKEN or "
                "OWSEC_USERNAME + OWSEC_PASSWORD (and OWPROV_REQUIRE_LIVE=1 to enforce)."
            )
            if os.environ.get("OWPROV_REQUIRE_LIVE", "").lower() in ("1", "true", "yes"):
                raise RuntimeError(msg)
            raise unittest.SkipTest(msg)

    def _create_temp_configuration(self):
        initial_sections = [
            {
                "name": "Services",
                "weight": 1,
                "configuration": {"services": {"ssh": {"port": 22}}},
            }
        ]
        payload = {
            "name": f"it-allow-empty-{uuid.uuid4().hex[:8]}",
            "description": "Integration test temporary configuration",
            "deviceTypes": ["tplink_archer-ax23-v1"],
            "deviceGroup": "ap",
            "configuration": initial_sections,
        }
        status, created = _http_json(
            "POST",
            f"{self.owprov_url}/configuration/0?deviceType=AP",
            payload,
            token=self.token,
        )
        self.assertEqual(status, 200, f"Failed to create temp configuration: {created}")
        config_id = created["id"]

        def _cleanup():
            del_status, del_body = _http_json(
                "DELETE",
                f"{self.owprov_url}/configuration/{config_id}",
                token=self.token,
            )
            self.assertIn(
                del_status,
                (200, 204),
                f"Failed to delete temp configuration {config_id} ({del_status}): {del_body}",
            )

        self.addCleanup(_cleanup)
        return config_id, created

    def _get_configuration(self, config_id):
        status, record = _http_json("GET", f"{self.owprov_url}/configuration/{config_id}", token=self.token)
        self.assertEqual(status, 200, f"Failed to fetch configuration {config_id}: {record}")
        return record

    def test_omitted_and_false_reject_empty_replacement_and_preserve_stored_sections(self):
        config_id, created = self._create_temp_configuration()
        expected_sections = created["configuration"]

        for query in ("deviceType=AP", "deviceType=AP&allowEmptyConfiguration=false"):
            with self.subTest(query=query):
                status, err = _http_json(
                    "PUT",
                    f"{self.owprov_url}/configuration/{config_id}?{query}",
                    {"name": created["name"], "configuration": []},
                    token=self.token,
                )
                self.assertEqual(status, 400, f"Expected 400 for {query}, got {status}: {err}")
                persisted = self._get_configuration(config_id)
                self.assertEqual(
                    _normalize_sections(persisted["configuration"]),
                    _normalize_sections(expected_sections),
                )

    def test_omitting_configuration_property_preserves_existing_sections(self):
        config_id, created = self._create_temp_configuration()
        expected_sections = created["configuration"]

        status, updated = _http_json(
            "PUT",
            f"{self.owprov_url}/configuration/{config_id}?deviceType=AP",
            {"name": f"{created['name']}-renamed", "description": "metadata-only update"},
            token=self.token,
        )
        self.assertEqual(status, 200, f"Metadata-only PUT failed: {updated}")
        persisted = self._get_configuration(config_id)
        self.assertEqual(persisted["name"], f"{created['name']}-renamed")
        self.assertEqual(
            _normalize_sections(persisted["configuration"]),
            _normalize_sections(expected_sections),
        )

    def test_nonempty_replacement_persists_new_sections(self):
        config_id, created = self._create_temp_configuration()
        replacement_sections = [
            {
                "name": "Metrics",
                "weight": 1,
                "configuration": {"metrics": {"statistics": {"interval": 60}}},
            }
        ]

        status, updated = _http_json(
            "PUT",
            f"{self.owprov_url}/configuration/{config_id}?deviceType=AP",
            {"name": created["name"], "configuration": replacement_sections},
            token=self.token,
        )
        self.assertEqual(status, 200, f"Non-empty replacement PUT failed: {updated}")
        persisted = self._get_configuration(config_id)
        self.assertEqual(
            _normalize_sections(persisted["configuration"]),
            _normalize_sections(replacement_sections),
        )

    def test_true_allow_empty_configuration_permits_explicit_deletion(self):
        config_id, created = self._create_temp_configuration()

        status, updated = _http_json(
            "PUT",
            f"{self.owprov_url}/configuration/{config_id}?deviceType=AP&allowEmptyConfiguration=true",
            {"name": created["name"], "configuration": []},
            token=self.token,
        )
        self.assertEqual(status, 200, f"Explicit empty deletion PUT failed: {updated}")
        persisted = self._get_configuration(config_id)
        self.assertEqual(persisted["configuration"], [])


if __name__ == "__main__":
    unittest.main()
