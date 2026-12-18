#!/usr/bin/env python3
"""Unit tests for .github/scripts/publish_nexus.py."""

import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Dict, List, Optional, Tuple

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import publish_nexus as pn  # noqa: E402


class MockTransport:
    """Deterministic HTTP mock for NexusV3Client tests."""

    def __init__(self, routes: List[Tuple[str, str, pn.HttpResponse]]) -> None:
        self._routes = list(routes)
        self.calls: List[Dict[str, object]] = []

    def __call__(
        self,
        method: str,
        url: str,
        headers: Dict[str, str],
        body: Optional[bytes],
        timeout: float,
    ) -> pn.HttpResponse:
        self.calls.append(
            {
                "method": method,
                "url": url,
                "headers": dict(headers),
                "body": body,
                "timeout": timeout,
            }
        )
        for idx, (r_method, r_substr, resp) in enumerate(self._routes):
            if r_method == method and r_substr in url:
                return self._routes.pop(idx)[2]
        raise AssertionError(f"Unexpected HTTP call: {method} {url}")


def _json_resp(status: int, payload: object, headers: Optional[Dict[str, str]] = None) -> pn.HttpResponse:
    return pn.HttpResponse(
        status=status,
        headers=headers or {"content-type": "application/json"},
        body=json.dumps(payload).encode("utf-8"),
    )


class TestParseSemVer(unittest.TestCase):
    def test_valid_versions(self):
        self.assertEqual(pn.parse_semver("v0.9.1"), pn.SemVer(0, 9, 1))
        self.assertEqual(pn.parse_semver("0.10.0"), pn.SemVer(0, 10, 0))
        self.assertEqual(pn.parse_semver("1.2.3"), pn.SemVer(1, 2, 3))

    def test_rejects_prerelease_and_invalid(self):
        for bad in ("v0.9.1-rc1", "0.9.1-beta.2", "v1.0.0-alpha", "latest", "", "0.9", "v01.2.3"):
            with self.subTest(bad=bad):
                with self.assertRaises(ValueError):
                    pn.parse_semver(bad)


class TestRedactSecrets(unittest.TestCase):
    def test_redacts_bearer_authorization_and_apikey(self):
        msg = "Authorization: Bearer eyJhbGciOiJIUzI1NiJ9.SECRET_PAYLOAD.SIG, apikey=raw_secret_key"
        redacted = pn.redact_secrets(msg, ("raw_secret_key",))
        self.assertNotIn("SECRET_PAYLOAD", redacted)
        self.assertNotIn("raw_secret_key", redacted)
        self.assertIn("Authorization: [REDACTED]", redacted)
        self.assertIn("apikey: [REDACTED]", redacted)


class TestDecidePublishAction(unittest.TestCase):
    def test_same_major_minor_updates_existing_file(self):
        files = [pn.RemoteFileVersion(file_id="1001", version="0.9.1", category="main")]
        decision = pn.decide_publish_action(pn.SemVer(0, 9, 2), files)
        self.assertEqual(decision.kind, "update_version")
        self.assertEqual(decision.file_id, "1001")
        self.assertEqual(decision.previous_version, "0.9.1")

    def test_new_major_minor_creates_new_file(self):
        files = [pn.RemoteFileVersion(file_id="1001", version="0.9.1", category="main")]
        decision = pn.decide_publish_action(pn.SemVer(0, 10, 0), files)
        self.assertEqual(decision.kind, "create_file")
        self.assertEqual(decision.file_id, "")

    def test_selects_matching_line_among_multiple_main_files(self):
        files = [
            pn.RemoteFileVersion(file_id="1001", version="0.9.1", category="main"),
            pn.RemoteFileVersion(file_id="1002", version="0.10.0", category="main"),
        ]
        decision = pn.decide_publish_action(pn.SemVer(0, 10, 1), files)
        self.assertEqual(decision.kind, "update_version")
        self.assertEqual(decision.file_id, "1002")

    def test_selects_highest_semver_when_multiple_files_share_same_line(self):
        files = [
            pn.RemoteFileVersion(file_id="1001", version="0.9.1", category="main"),
            pn.RemoteFileVersion(file_id="1005", version="0.9.3", category="main"),
            pn.RemoteFileVersion(file_id="1002", version="0.9.2", category="main"),
        ]
        decision = pn.decide_publish_action(pn.SemVer(0, 9, 4), files)
        self.assertEqual(decision.kind, "update_version")
        self.assertEqual(decision.file_id, "1005")

    def test_exact_version_match_skips_idempotently(self):
        files = [
            pn.RemoteFileVersion(file_id="1001", version_id="ver-92", version="0.9.2", category="main"),
        ]
        decision = pn.decide_publish_action(pn.SemVer(0, 9, 2), files)
        self.assertEqual(decision.kind, "skip")
        self.assertEqual(decision.file_id, "1001")
        self.assertEqual(decision.version_id, "ver-92")

    def test_ignores_old_archived_and_optional_categories_for_main_target(self):
        files = [
            pn.RemoteFileVersion(file_id="2001", version="0.9.1", category="old"),
            pn.RemoteFileVersion(file_id="2002", version="0.9.1", category="old_version"),
            pn.RemoteFileVersion(file_id="2003", version="0.9.1", category="archived"),
            pn.RemoteFileVersion(file_id="2004", version="0.9.1", category="optional"),
            pn.RemoteFileVersion(file_id="2005", version="0.9.1", category="removed"),
        ]
        decision = pn.decide_publish_action(pn.SemVer(0, 9, 2), files)
        self.assertEqual(decision.kind, "create_file")

    def test_empty_file_list_creates_file(self):
        decision = pn.decide_publish_action(pn.SemVer(0, 9, 2), [])
        self.assertEqual(decision.kind, "create_file")


class TestPublishWorkflowHttp(unittest.TestCase):
    def _make_archive(self, tmp: Path) -> Path:
        p = tmp / "EDPE(v0.9.2).zip"
        p.write_bytes(b"PK\x03\x04FAKE_ZIP_CONTENT")
        return p

    def test_full_update_version_flow(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = self._make_archive(tmp)
            gh_out = tmp / "gh_out.txt"
            summary = tmp / "summary.md"

            transport = MockTransport(
                [
                    ("GET", "/mods/12345/files", _json_resp(200, {"data": {"mod_files": [{"id": "file-9", "name": "EDPE", "is_active": True}]}})),
                    ("GET", "/mod-files/file-9/versions", _json_resp(200, {"data": {"versions": [{"id": "ver-91", "version": "0.9.1", "category": "main", "name": "EDPE(v0.9.1)"}]}})),
                    ("POST", "/uploads", _json_resp(201, {"data": {"id": "up-1", "state": "created", "presigned_url": "https://storage.example/upload/up-1?X-Amz-Signature=SECRET_SIG"}})),
                    ("PUT", "https://storage.example/upload/up-1", pn.HttpResponse(200, {}, b"")),
                    ("POST", "/uploads/up-1/finalise", _json_resp(200, {"data": {"id": "up-1", "state": "created"}})),
                    ("GET", "/uploads/up-1", _json_resp(200, {"data": {"id": "up-1", "state": "available"}})),
                    ("POST", "/mod-files/file-9/versions", _json_resp(201, {"data": {"file": {"id": "file-9"}, "version": {"id": "ver-92", "position": "2"}}})),
                    ("POST", "/mods/12345/changelogs", _json_resp(201, {"data": {"version": "0.9.2", "changelog": "Fixed bugs"}})),
                ]
            )
            client = pn.NexusV3Client(
                api_key="SUPER_SECRET_KEY_123",
                transport=transport,
                sleep_fn=lambda _: None,
            )

            res = pn.publish_to_nexus(
                client=client,
                mod_id="12345",
                version_str="v0.9.2",
                archive_path=archive,
                changelog="Fixed bugs",
                github_output=gh_out,
                step_summary=summary,
            )

            self.assertEqual(res["action"], "update_version")
            self.assertEqual(res["file_id"], "file-9")
            self.assertEqual(res["version_id"], "ver-92")
            self.assertTrue(res["published"])

            # Verify PUT did NOT send apikey and DID send Content-MD5 and exact Content-Disposition
            put_call = [c for c in transport.calls if c["method"] == "PUT"][0]
            self.assertNotIn("apikey", put_call["headers"])
            self.assertIn("Content-MD5", put_call["headers"])
            self.assertEqual(
                put_call["headers"].get("Content-Disposition"),
                'attachment; filename="EDPE(v0.9.2).zip"',
            )

            # Verify update payload flags
            ver_call = [c for c in transport.calls if c["method"] == "POST" and "/mod-files/file-9/versions" in c["url"]][0]
            ver_body = json.loads(ver_call["body"].decode("utf-8"))
            self.assertTrue(ver_body["archive_existing_file"])
            self.assertTrue(ver_body["primary_mod_manager_download"])
            self.assertFalse(ver_body["allow_mod_manager_download"])
            self.assertTrue(ver_body["update_mod_version"])
            self.assertEqual(ver_body["file_category"], "main")

            # Verify outputs and summary contain no secret
            self.assertIn("published=true", gh_out.read_text(encoding="utf-8"))
            self.assertNotIn("SUPER_SECRET_KEY_123", summary.read_text(encoding="utf-8"))

    def test_full_create_file_flow(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = self._make_archive(tmp)
            transport = MockTransport(
                [
                    ("GET", "/mods/12345/files", _json_resp(200, {"data": {"mod_files": [{"id": "file-9", "name": "EDPE", "is_active": True}]}})),
                    ("GET", "/mod-files/file-9/versions", _json_resp(200, {"data": {"versions": [{"id": "ver-91", "version": "0.9.1", "category": "main"}]}})),
                    ("POST", "/uploads", _json_resp(201, {"data": {"id": "up-2", "state": "created", "presigned_url": "https://storage.example/upload/up-2"}})),
                    ("PUT", "https://storage.example/upload/up-2", pn.HttpResponse(200, {}, b"")),
                    ("POST", "/uploads/up-2/finalise", _json_resp(200, {"data": {"id": "up-2", "state": "available"}})),
                    ("GET", "/uploads/up-2", _json_resp(200, {"data": {"id": "up-2", "state": "available"}})),
                    ("POST", "/mod-files", _json_resp(201, {"data": {"id": "file-10", "game_scoped_id": "99", "name": "EDPE(v0.10.0)", "file_category": "main"}})),
                    ("POST", "/mods/12345/changelogs", _json_resp(201, {"data": {"version": "0.10.0", "changelog": "New minor"}})),
                ]
            )
            client = pn.NexusV3Client(api_key="KEY", transport=transport, sleep_fn=lambda _: None)

            res = pn.publish_to_nexus(
                client=client,
                mod_id="12345",
                version_str="v0.10.0",
                archive_path=archive,
                changelog="New minor",
            )
            self.assertEqual(res["action"], "create_file")
            self.assertEqual(res["file_id"], "file-10")
            self.assertTrue(res["published"])

            create_call = [c for c in transport.calls if c["method"] == "POST" and c["url"].endswith("/mod-files")][0]
            create_body = json.loads(create_call["body"].decode("utf-8"))
            self.assertEqual(create_body["mod_id"], "12345")
            self.assertEqual(create_body["file_category"], "main")
            self.assertTrue(create_body["primary_mod_manager_download"])
            self.assertFalse(create_body["allow_mod_manager_download"])
            self.assertTrue(create_body["update_mod_version"])

    def test_dry_run_issues_zero_post_or_put_requests(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = self._make_archive(tmp)
            transport = MockTransport(
                [
                    ("GET", "/mods/12345/files", _json_resp(200, {"data": {"mod_files": []}})),
                ]
            )
            client = pn.NexusV3Client(api_key="KEY", transport=transport, sleep_fn=lambda _: None)
            res = pn.publish_to_nexus(
                client=client,
                mod_id="12345",
                version_str="v0.10.0",
                archive_path=archive,
                dry_run=True,
            )
            self.assertEqual(res["action"], "create_file")
            self.assertFalse(res["published"])
            methods = [c["method"] for c in transport.calls]
            self.assertEqual(methods, ["GET"])

    def test_retries_on_429_and_503_then_succeeds(self):
        sleeps: List[float] = []
        transport = MockTransport(
            [
                ("GET", "/mods/12345/files", _json_resp(429, {"error": "rate limited"}, headers={"retry-after": "2"})),
                ("GET", "/mods/12345/files", _json_resp(503, {"error": "unavailable"})),
                ("GET", "/mods/12345/files", _json_resp(200, {"data": {"mod_files": []}})),
            ]
        )
        client = pn.NexusV3Client(
            api_key="KEY",
            transport=transport,
            sleep_fn=sleeps.append,
            max_attempts=3,
        )
        versions = client.list_mod_file_versions("12345")
        self.assertEqual(versions, [])
        self.assertEqual(len(transport.calls), 3)
        self.assertEqual(sleeps[0], 2.0)

    def test_no_retry_on_401_or_422_and_redacts_api_key(self):
        secret = "NEXUS_TOP_SECRET_TOKEN_XYZ"
        for status in (401, 422):
            with self.subTest(status=status):
                transport = MockTransport(
                    [
                        ("GET", "/mods/12345/files", pn.HttpResponse(status, {}, f"Invalid apikey={secret}".encode("utf-8"))),
                    ]
                )
                client = pn.NexusV3Client(
                    api_key=secret,
                    transport=transport,
                    sleep_fn=lambda _: None,
                    max_attempts=3,
                )
                with self.assertRaises(pn.NexusApiError) as ctx:
                    client.list_mod_file_versions("12345")
                self.assertEqual(len(transport.calls), 1)
                self.assertNotIn(secret, str(ctx.exception))
                self.assertIn("[REDACTED]", str(ctx.exception))

    def test_presigned_url_query_params_stripped_from_error(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = self._make_archive(tmp)
            transport = MockTransport(
                [
                    ("POST", "/uploads", _json_resp(201, {"data": {"id": "up-1", "state": "created", "presigned_url": "https://storage.example/upload/up-1?X-Amz-Signature=SECRET_SIG_999"}})),
                    ("PUT", "https://storage.example/upload/up-1", pn.HttpResponse(403, {}, b"SignatureDoesNotMatch")),
                ]
            )
            client = pn.NexusV3Client(api_key="KEY", transport=transport, sleep_fn=lambda _: None)
            with self.assertRaises(pn.NexusApiError) as ctx:
                client.upload_archive(archive)
            self.assertNotIn("SECRET_SIG_999", str(ctx.exception))
            self.assertIn("https://storage.example/upload/up-1", str(ctx.exception))

    def test_rejects_description_over_255_chars_before_any_http_call(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = self._make_archive(tmp)
            transport = MockTransport([])
            client = pn.NexusV3Client(api_key="KEY", transport=transport)

            with self.assertRaises(ValueError):
                pn.publish_to_nexus(
                    client=client,
                    mod_id="12345",
                    version_str="v0.9.2",
                    archive_path=archive,
                    description="x" * 256,
                )
            self.assertEqual(transport.calls, [])

    def test_blocks_prerelease_before_any_http_call(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = self._make_archive(tmp)
            transport = MockTransport([])
            client = pn.NexusV3Client(api_key="KEY", transport=transport)

            with self.assertRaises(ValueError):
                pn.publish_to_nexus(
                    client=client,
                    mod_id="12345",
                    version_str="v0.9.2-rc1",
                    archive_path=archive,
                )
            self.assertEqual(transport.calls, [])

    def test_rejects_missing_explicit_changelog_file_in_cli(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = self._make_archive(tmp)
            rc = pn.main(
                [
                    "--mod-id", "12345",
                    "--version", "v0.9.2",
                    "--archive", str(archive),
                    "--changelog-file", str(tmp / "nonexistent.txt"),
                    "--api-key", "KEY",
                ]
            )
            self.assertEqual(rc, 1)


    def test_multipart_upload_flow_above_single_part_limit(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = tmp / "EDPE(v0.10.0).zip"
            payload_bytes = b"0123456789abcdefghijXYZ12"  # 25 bytes -> 10 + 10 + 5
            archive.write_bytes(payload_bytes)

            transport = MockTransport(
                [
                    (
                        "POST",
                        "/uploads/multipart",
                        _json_resp(
                            201,
                            {
                                "data": {
                                    "id": "mp-1",
                                    "state": "created",
                                    "part_size_bytes": 10,
                                    "part_presigned_urls": [
                                        "https://storage.example/part/1?sig=s1",
                                        "https://storage.example/part/2?sig=s2",
                                        "https://storage.example/part/3?sig=s3",
                                    ],
                                    "complete_presigned_url": "https://storage.example/complete?sig=sc",
                                }
                            },
                        ),
                    ),
                    ("PUT", "https://storage.example/part/1", pn.HttpResponse(200, {"etag": '"etag1"'}, b"")),
                    ("PUT", "https://storage.example/part/2", pn.HttpResponse(200, {"etag": '"etag2"'}, b"")),
                    ("PUT", "https://storage.example/part/3", pn.HttpResponse(200, {"etag": '"etag3"'}, b"")),
                    ("POST", "https://storage.example/complete", pn.HttpResponse(200, {}, b"<CompleteMultipartUploadResult/>")),
                    ("POST", "/uploads/mp-1/finalise", _json_resp(200, {"data": {"id": "mp-1", "state": "created"}})),
                    ("GET", "/uploads/mp-1", _json_resp(200, {"data": {"id": "mp-1", "state": "available"}})),
                ]
            )
            client = pn.NexusV3Client(
                api_key="SECRET_MP_KEY",
                single_part_limit=10,
                transport=transport,
                sleep_fn=lambda _: None,
            )

            upload_id = client.upload_archive(archive)
            self.assertEqual(upload_id, "mp-1")

            put_calls = [c for c in transport.calls if c["method"] == "PUT"]
            self.assertEqual([c["body"] for c in put_calls], [b"0123456789", b"abcdefghij", b"XYZ12"])
            for c in put_calls:
                self.assertNotIn("apikey", c["headers"])

            complete_call = [c for c in transport.calls if c["method"] == "POST" and "/complete" in c["url"]][0]
            self.assertNotIn("apikey", complete_call["headers"])
            self.assertEqual(complete_call["headers"].get("Content-Type"), "application/xml")
            xml_text = complete_call["body"].decode("utf-8")
            self.assertIn("<PartNumber>1</PartNumber>", xml_text)
            self.assertIn("<ETag>etag1</ETag>", xml_text)
            self.assertIn("<PartNumber>3</PartNumber>", xml_text)
            self.assertIn("<ETag>etag3</ETag>", xml_text)

    def test_multipart_upload_fails_when_etag_missing(self):
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            archive = tmp / "EDPE(v0.10.0).zip"
            archive.write_bytes(b"0123456789abcde")

            transport = MockTransport(
                [
                    (
                        "POST",
                        "/uploads/multipart",
                        _json_resp(
                            201,
                            {
                                "data": {
                                    "id": "mp-2",
                                    "state": "created",
                                    "part_size_bytes": 10,
                                    "part_presigned_urls": [
                                        "https://storage.example/part/1",
                                        "https://storage.example/part/2",
                                    ],
                                    "complete_presigned_url": "https://storage.example/complete",
                                }
                            },
                        ),
                    ),
                    ("PUT", "https://storage.example/part/1", pn.HttpResponse(200, {}, b"")),
                ]
            )
            client = pn.NexusV3Client(
                api_key="KEY",
                single_part_limit=10,
                transport=transport,
                sleep_fn=lambda _: None,
            )
            with self.assertRaises(pn.NexusApiError) as ctx:
                client.upload_archive(archive)
            self.assertIn("ETag", str(ctx.exception))

if __name__ == "__main__":
    unittest.main()
