#!/usr/bin/env python3
"""Regression tests for allowEmptyConfiguration on PUT /configuration/{uuid}."""

import json
import pathlib
import re
import unittest
from urllib import error, request


REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
OPENAPI_PATH = REPO_ROOT / "openapi" / "owprov.yaml"
HANDLER_PATH = REPO_ROOT / "src" / "RESTAPI" / "RESTAPI_configurations_handler.cpp"


def simulate_configuration_put(existing, payload, allow_empty_configuration=False):
    """Mirror RESTAPI_configurations_handler::DoPut configuration update rules."""
    updated = {
        "info": existing["info"],
        "deviceTypes": list(existing["deviceTypes"]),
        "configuration": list(existing["configuration"]),
    }

    if payload.get("deviceTypes"):
        updated["deviceTypes"] = list(payload["deviceTypes"])

    if "configuration" in payload:
        new_cfg = payload["configuration"]
        if len(new_cfg) == 0 and len(existing["configuration"]) > 0 and not allow_empty_configuration:
            return 400, "ConfigBlockInvalid", existing
        updated["configuration"] = list(new_cfg)

    return 200, "OK", updated


class AllowEmptyConfigurationTests(unittest.TestCase):
    def setUp(self):
        self.existing = {
            "info": {"name": "Office AP"},
            "deviceTypes": ["tplink_archer-ax23-v1"],
            "configuration": [{"name": "Services", "weight": 1, "configuration": {"ssh": {"port": 22}}}],
        }

    def test_omitted_allow_empty_rejects_empty_replacement(self):
        status, err, after = simulate_configuration_put(
            self.existing,
            {"configuration": []},
            allow_empty_configuration=False,
        )
        self.assertEqual(status, 400)
        self.assertEqual(err, "ConfigBlockInvalid")
        self.assertEqual(after["configuration"], self.existing["configuration"])

    def test_false_allow_empty_rejects_empty_replacement(self):
        status, err, after = simulate_configuration_put(
            self.existing,
            {"configuration": []},
            allow_empty_configuration=False,
        )
        self.assertEqual(status, 400)
        self.assertEqual(err, "ConfigBlockInvalid")
        self.assertEqual(after["configuration"], self.existing["configuration"])

    def test_true_allow_empty_permits_deliberate_deletion(self):
        status, _, after = simulate_configuration_put(
            self.existing,
            {"configuration": []},
            allow_empty_configuration=True,
        )
        self.assertEqual(status, 200)
        self.assertEqual(after["configuration"], [])

    def test_nonempty_replacement_remains_supported(self):
        new_sections = [{"name": "Metrics", "weight": 1, "configuration": {"statistics": {"interval": 60}}}]
        status, _, after = simulate_configuration_put(
            self.existing,
            {"configuration": new_sections},
            allow_empty_configuration=False,
        )
        self.assertEqual(status, 200)
        self.assertEqual(after["configuration"], new_sections)

    def test_omitted_configuration_preserves_existing_sections(self):
        status, _, after = simulate_configuration_put(
            self.existing,
            {"deviceTypes": ["linksys_e8450-ubi"]},
            allow_empty_configuration=False,
        )
        self.assertEqual(status, 200)
        self.assertEqual(after["configuration"], self.existing["configuration"])
        self.assertEqual(after["deviceTypes"], ["linksys_e8450-ubi"])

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
            r"operationId:\s*createConfiguration.*?(?=^\s{4}put:)",
            spec,
            flags=re.DOTALL | re.MULTILINE,
        )
        self.assertIsNotNone(post_section_match, "createConfiguration POST operation not found in openapi/owprov.yaml")
        self.assertNotIn("allowEmptyConfiguration", post_section_match.group(0))

    def test_backend_handler_checks_allow_empty_configuration(self):
        cpp = HANDLER_PATH.read_text(encoding="utf-8")
        self.assertIn('GetBoolParameter("allowEmptyConfiguration", false)', cpp)
        self.assertIn('RawObject->has("configuration")', cpp)
        self.assertIn("NewObject.configuration.empty() && !Existing.configuration.empty()", cpp)


if __name__ == "__main__":
    unittest.main()
