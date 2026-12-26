import hashlib
import unittest

from verify_preview import check_permissions
from verify_release_pair import check_device, verify_profile


BUNDLE = "com.pomelotech.hsm"
WRITE_CODE = "ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY"
WIFI = "ohos.permission.GET_WIFI_INFO"
FILES = "ohos.permission.FILE_ACCESS_PERSIST"
BASE = ["ohos.permission.INTERNET", "ohos.permission.GET_NETWORK_INFO", FILES]


def module(*permissions):
    return {"requestPermissions": [{"name": name} for name in permissions]}


def profile():
    return {
        "bundle-info": {"bundle-name": BUNDLE, "distribution-certificate": "test"},
        "type": "release", "app-distribution-type": "internaltesting",
        "validity": {"not-before": 1, "not-after": 4102444800},
        "acls": {"allowed-acls": [WRITE_CODE, FILES, "ohos.permission.READ_PASTEBOARD"]},
        "debug-info": {"device-ids": ["device-A"]},
    }


class ReleasePermissions(unittest.TestCase):
    def test_hsm_requires_write_code_even_when_profile_allows_it(self):
        verify_profile(profile(), "internaltesting", BUNDLE, "device-A")
        with self.assertRaisesRegex(ValueError, "ALLOW_WRITABLE_CODE_MEMORY"):
            check_permissions(module(*BASE), BUNDLE)
        with self.assertRaisesRegex(ValueError, "GET_WIFI_INFO"):
            check_permissions(module(*BASE, WRITE_CODE), BUNDLE)
        check_permissions(module(*BASE, WRITE_CODE, WIFI), BUNDLE)
        check_permissions(module(*BASE), "com.pomelotech.iharmonymac")

    def test_no_unneeded_pasteboard_or_duplicates(self):
        for extra in ("ohos.permission.READ_PASTEBOARD", "ohos.permission.LOCATION",
                      "ohos.permission.SET_WIFI_INFO", FILES):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                check_permissions(module(*BASE, WRITE_CODE, WIFI, extra), BUNDLE)

    def test_profile_must_authorize_both_runtime_acls(self):
        for name in (WRITE_CODE, FILES):
            test = profile()
            test["acls"]["allowed-acls"].remove(name)
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "missing release ACLs"):
                verify_profile(test, "internaltesting", BUNDLE)

    def test_device_and_distribution_are_distinct_checks(self):
        test = profile()
        with self.assertRaisesRegex(ValueError, "not authorized"):
            verify_profile(test, "internaltesting", BUNDLE, "device-B")
        with self.assertRaisesRegex(ValueError, "expected release"):
            verify_profile(test, "app_gallery", BUNDLE)
        test["app-distribution-type"] = "app_gallery"
        with self.assertRaisesRegex(ValueError, "device restriction"):
            verify_profile(test, "app_gallery", BUNDLE)
        del test["debug-info"]
        verify_profile(test, "app_gallery", BUNDLE)
        test["type"] = "debug"
        with self.assertRaisesRegex(ValueError, "expected release"):
            verify_profile(test, "app_gallery", BUNDLE)

    def test_installed_grants_follow_permission_order(self):
        identity = {"bundleName": BUNDLE, "versionName": "1.0.4", "versionCode": 115}
        manifest = {"app": identity, "module": module(*BASE, WRITE_CODE, WIFI)}
        test = profile()
        test["bundle-info"].update({
            "app-identifier": "test",
            "distribution-certificate": "-----BEGIN CERTIFICATE-----\ndGVzdA==\n-----END CERTIFICATE-----",
        })
        app = dict(identity, appProvisionType="release", appDistributionType="internaltesting",
                   debug=False, fingerprint=hashlib.sha256(b"test").hexdigest())
        installed = {"applicationInfo": app, "appIdentifier": "test",
                     "reqPermissions": [WRITE_CODE, WIFI, *BASE], "reqPermissionStates": [0, 0, 0, 0, 0]}
        check_device(installed, manifest, test)
        installed["reqPermissionStates"][0] = -1
        with self.assertRaisesRegex(ValueError, "ALLOW_WRITABLE_CODE_MEMORY"):
            check_device(installed, manifest, test)
        app["debug"] = True
        with self.assertRaisesRegex(ValueError, "Release test package"):
            check_device(installed, manifest, test)
