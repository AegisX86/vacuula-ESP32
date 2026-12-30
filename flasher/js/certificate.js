/*
 * Vacuula ESP32 flasher, TLS certificate
 *
 * Author: Aigis (P.R_Aigis), 2026
 *
 * The robots connect over TLS to what they believe is Neato's cloud, so
 * the board needs a certificate for those names. This makes the same
 * self-signed certificate as scripts/certificate.py (and upstream's
 * server/ssl/vacuula.cnf), reads one the user already has, and writes the
 * backup file.
 *
 * The key is made by the browser's own WebCrypto and never leaves the
 * page, except into the board and, if asked for, the backup file.
 * @peculiar/x509 (MIT) builds and reads the certificate itself; see
 * vendor/README.md for how that file is made.
 */
import * as x509 from "../vendor/x509.js";

x509.cryptoProvider.set(crypto);

// ---------------------------------------------------------------------------
//   Making a certificate
// ---------------------------------------------------------------------------

// Same subject and names as scripts/certificate.py
const SUBJECT = [{ O: ["Selfhosted, selfsigned Vacuula"] }, { OU: ["Vacuula"] }, { CN: ["Vacuula"] }];
const NEATO_NAMES = [".neatocloud.com", "*.neatocloud.com", "orbital.neatocloud.com", "vacuula.local"];
const VALID_DAYS = 3650;
const DAY_MS = 24 * 60 * 60 * 1000;

const RSA_2048 = {
  name: "RSASSA-PKCS1-v1_5",
  hash: "SHA-256",
  publicExponent: new Uint8Array([1, 0, 1]),
  modulusLength: 2048,
};

/** PEM text with the trailing newline that PEM files normally have. */
function withNewline(pem) {
  return pem.endsWith("\n") ? pem : pem + "\n";
}

/**
 * A new key and self-signed certificate for the board, as PEM text:
 * { certificate, privateKey }. The key is unencrypted PKCS#8, which is
 * what mbedTLS on the board reads.
 */
export async function makeCertificate(hostname) {
  const keys = await crypto.subtle.generateKey(RSA_2048, true, ["sign", "verify"]);
  const names = [...NEATO_NAMES];
  if (hostname && !names.includes(`${hostname}.local`)) names.push(`${hostname}.local`);

  const now = Date.now();
  const certificate = await x509.X509CertificateGenerator.createSelfSigned({
    name: SUBJECT,
    keys,
    signingAlgorithm: RSA_2048,
    notBefore: new Date(now - DAY_MS), // a day of slack for a robot whose clock is behind
    notAfter: new Date(now + VALID_DAYS * DAY_MS),
    extensions: [
      await x509.SubjectKeyIdentifierExtension.create(keys.publicKey),
      await x509.AuthorityKeyIdentifierExtension.create(keys.publicKey),
      new x509.BasicConstraintsExtension(true, undefined, true),
      new x509.KeyUsagesExtension(
        x509.KeyUsageFlags.digitalSignature | x509.KeyUsageFlags.keyCertSign | x509.KeyUsageFlags.cRLSign,
        true,
      ),
      new x509.SubjectAlternativeNameExtension(names.map((value) => ({ type: "dns", value }))),
    ],
  });

  const privateKey = await crypto.subtle.exportKey("pkcs8", keys.privateKey);
  return {
    certificate: withNewline(certificate.toString("pem")),
    privateKey: withNewline(x509.PemConverter.encode(privateKey, "PRIVATE KEY")),
  };
}

// ---------------------------------------------------------------------------
//   Reading the user's own files
// ---------------------------------------------------------------------------

const PEM_BLOCK = /-----BEGIN ([A-Z0-9 ]+)-----[\s\S]*?-----END \1-----/g;

/**
 * The certificate and private key found in some text files (cert.pem and
 * privkey.pem, or one combined file such as the backup). Returns
 * { certificate, privateKey, problem }; problem says what is missing.
 * When a file has a chain, the first certificate is the board's own.
 */
export function findCertificateAndKey(texts) {
  let certificate = "";
  let privateKey = "";
  let encrypted = false;
  for (const text of texts) {
    for (const match of text.replace(/\r\n/g, "\n").matchAll(PEM_BLOCK)) {
      const label = match[1];
      if (label === "CERTIFICATE" && !certificate) certificate = withNewline(match[0]);
      else if (label === "ENCRYPTED PRIVATE KEY") encrypted = true;
      else if (label.endsWith("PRIVATE KEY") && !privateKey) privateKey = withNewline(match[0]);
    }
  }
  let problem = "";
  if (!privateKey && encrypted) problem = "The private key is password protected. The board needs an unencrypted key.";
  else if (!certificate && !privateKey) problem = "No certificate or private key found in these files.";
  else if (!certificate) problem = "Found a private key, but no certificate. Pick both files.";
  else if (!privateKey) problem = "Found a certificate, but no private key. Pick both files.";
  return { certificate, privateKey, problem };
}

/**
 * Whether a private key belongs to a certificate: true, false, or null
 * when this browser can't tell (keys in the older "RSA PRIVATE KEY" form,
 * which WebCrypto can't load; the board reads those fine). A mismatched
 * pair would make every robot connection fail, so it is worth checking.
 */
export async function keyMatchesCertificate(certificatePem, privateKeyPem) {
  if (!privateKeyPem.includes("-----BEGIN PRIVATE KEY-----")) return null;
  try {
    const certificate = new x509.X509Certificate(certificatePem);
    const algorithm = { ...certificate.publicKey.algorithm, hash: "SHA-256" };
    const signing = algorithm.name === "ECDSA" ? { name: "ECDSA", hash: "SHA-256" } : algorithm;
    const privateKey = await crypto.subtle.importKey(
      "pkcs8",
      x509.PemConverter.decode(privateKeyPem)[0],
      algorithm,
      false,
      ["sign"],
    );
    const publicKey = await certificate.publicKey.export(algorithm, ["verify"]);
    const sample = new TextEncoder().encode("vacuula key check");
    const signature = await crypto.subtle.sign(signing, privateKey, sample);
    return await crypto.subtle.verify(signing, publicKey, signature, sample);
  } catch {
    return false; // the key is for another kind of certificate
  }
}

/**
 * The facts about a certificate worth showing: { fingerprint, expires,
 * names }. The fingerprint is the first 8 bytes of the SHA-256, as
 * make_settings.py --show prints it.
 */
export async function describeCertificate(certificatePem) {
  const certificate = new x509.X509Certificate(certificatePem);
  const digest = new Uint8Array(await certificate.getThumbprint("SHA-256"));
  const fingerprint = [...digest.subarray(0, 8)]
    .map((byte) => byte.toString(16).padStart(2, "0").toUpperCase())
    .join(":");
  const alternativeNames = certificate.getExtension(x509.SubjectAlternativeNameExtension);
  const names = alternativeNames ? alternativeNames.names.items.map((item) => item.value) : [];
  return { fingerprint, expires: certificate.notAfter, names };
}

// ---------------------------------------------------------------------------
//   Backup file
// ---------------------------------------------------------------------------

/**
 * One text file with the certificate and the key. Text before a PEM
 * block is allowed, so the file explains itself; this flasher and
 * openssl both read it.
 */
export function backupText(certificate, privateKey) {
  const date = new Date().toISOString().slice(0, 10);
  return [
    `Vacuula ESP32 TLS certificate and private key, saved ${date}.`,
    "",
    "Keep this file private. With it, anyone on your network could pose as",
    "your Vacuula server to your robots. To put it back on a board, choose",
    "\"Use my own files\" in the flasher and pick this file.",
    "",
    certificate.trim(),
    privateKey.trim(),
    "",
  ].join("\n");
}
