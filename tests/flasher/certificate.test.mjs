/*
 * Flasher tests: the TLS certificate
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 *   node --test "tests/flasher/*.test.mjs"
 *
 * Needs flasher/vendor/x509.js (npm run vendor in flasher/) and Python 3
 * with cryptography. With VACUULA_HOST_BUILD set, also checks that the
 * server's mbedTLS (as on the board) loads the certificate and a robot
 * trusting it logs in.
 */
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { existsSync, mkdtempSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join, resolve } from "node:path";
import { test } from "node:test";
import { fileURLToPath } from "node:url";

const here = dirname(fileURLToPath(import.meta.url));
const bundle = join(here, "..", "..", "flasher", "vendor", "x509.js");
const skip = !existsSync(bundle) && "flasher/vendor/x509.js missing (npm run vendor in flasher/)";
const hostBuild = process.env.VACUULA_HOST_BUILD ? resolve(process.env.VACUULA_HOST_BUILD) : null;

// Imported only when the library is there, so the other test files still run without it
const certificate = skip ? null : await import("../../flasher/js/certificate.js");

/** Run Python with cryptography; the script's stdout is returned. */
function python(code) {
  return execFileSync("python3", ["-c", code], { encoding: "utf8" });
}

/** A key pair made by Python, as { certificate, privateKey } PEM; kind is "rsa", "rsa-pkcs1" or "ec". */
function pythonPair(kind) {
  const output = python(`
import sys, json
sys.path.insert(0, ${JSON.stringify(join(here, "..", "..", "scripts"))})
import certificate
from cryptography.hazmat.primitives import serialization, hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography import x509
import datetime
if "${kind}" == "ec":
    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(x509.oid.NameOID.COMMON_NAME, "ec test")])
    now = datetime.datetime.now(datetime.timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name).public_key(key.public_key())
            .serial_number(1).not_valid_before(now).not_valid_after(now + datetime.timedelta(days=1))
            .sign(key, hashes.SHA256()))
    cert_pem = cert.public_bytes(serialization.Encoding.PEM)
    key_pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
else:
    cert_pem, key_pem = certificate.make_certificate("test")
    if "${kind}" == "rsa-pkcs1":
        key = serialization.load_pem_private_key(key_pem, None)
        key_pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.TraditionalOpenSSL, serialization.NoEncryption())
print(json.dumps({"certificate": cert_pem.decode(), "privateKey": key_pem.decode(), "describe": certificate.describe(cert_pem)}))
`);
  return JSON.parse(output);
}

test("a new certificate matches scripts/certificate.py, and the server accepts it", { skip }, async () => {
  const made = await certificate.makeCertificate("vacuula-esp");
  const folder = mkdtempSync(join(tmpdir(), "vacuula-cert-"));
  writeFileSync(join(folder, "cert.pem"), made.certificate);
  writeFileSync(join(folder, "privkey.pem"), made.privateKey);
  const extra = hostBuild ? [hostBuild, join(folder, "host")] : [];
  let output;
  try {
    output = execFileSync("python3", [join(here, "check_certificate.py"), join(folder, "cert.pem"), join(folder, "privkey.pem"), ...extra], { encoding: "utf8" });
  } catch (error) {
    assert.fail(error.stdout + error.stderr);
  }
  assert.match(output, /ok {3}subject is CN=Vacuula,OU=Vacuula,O=Selfhosted\\, selfsigned Vacuula/);
  if (hostBuild) assert.match(output, /ok {3}a robot trusting only this certificate logs in/);
  const facts = await certificate.describeCertificate(made.certificate);
  assert.ok(facts.names.includes("vacuula-esp.local") && facts.names.includes("*.neatocloud.com"));
});

test("the user's own files are found in any order and form", { skip }, async () => {
  const pair = pythonPair("rsa");
  const { findCertificateAndKey, backupText } = certificate;
  const expect = (texts, problem) => {
    const found = findCertificateAndKey(texts);
    assert.equal(found.problem, problem, JSON.stringify(texts).slice(0, 80));
    if (!problem) {
      assert.equal(found.certificate.trim(), pair.certificate.trim());
      assert.equal(found.privateKey.trim(), pair.privateKey.trim());
    }
  };
  expect([pair.certificate, pair.privateKey], "");
  expect([pair.privateKey, pair.certificate], "");
  expect([backupText(pair.certificate, pair.privateKey)], "");
  expect([(pair.certificate + pair.privateKey).replace(/\n/g, "\r\n")], "");
  // A chain: the board's own certificate comes first
  expect([pair.certificate + pythonPair("ec").certificate, pair.privateKey], "");
  expect([pair.certificate], "Found a certificate, but no private key. Pick both files.");
  expect([pair.privateKey], "Found a private key, but no certificate. Pick both files.");
  expect(["hello"], "No certificate or private key found in these files.");
  expect(
    [pair.certificate, "-----BEGIN ENCRYPTED PRIVATE KEY-----\nMIIF\n-----END ENCRYPTED PRIVATE KEY-----\n"],
    "The private key is password protected. The board needs an unencrypted key.",
  );
});

test("a key is checked against its certificate", { skip }, async () => {
  const rsa = pythonPair("rsa");
  const other = pythonPair("rsa");
  const ec = pythonPair("ec");
  const pkcs1 = pythonPair("rsa-pkcs1");
  const made = await certificate.makeCertificate("x");
  const { keyMatchesCertificate } = certificate;
  assert.equal(await keyMatchesCertificate(rsa.certificate, rsa.privateKey), true);
  assert.equal(await keyMatchesCertificate(made.certificate, made.privateKey), true);
  assert.equal(await keyMatchesCertificate(ec.certificate, ec.privateKey), true);
  assert.equal(await keyMatchesCertificate(rsa.certificate, other.privateKey), false);
  assert.equal(await keyMatchesCertificate(rsa.certificate, ec.privateKey), false);
  assert.equal(await keyMatchesCertificate(pkcs1.certificate, pkcs1.privateKey), null); // can't tell; board can
});

test("the fingerprint is the one make_settings.py --show prints", { skip }, async () => {
  const pair = pythonPair("rsa");
  const facts = await certificate.describeCertificate(pair.certificate);
  assert.ok(pair.describe.startsWith(`SHA256 ${facts.fingerprint}...`), `${pair.describe} vs ${facts.fingerprint}`);
});
