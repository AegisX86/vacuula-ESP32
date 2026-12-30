"""
Vacuula ESP32, TLS certificate for the robots

Author: Aigis (P.R_Aigis), 2026

The robots connect over TLS to what they believe is Neato's cloud, so the
server needs a certificate for those names. This makes a self-signed one
with the same subject and extensions as upstream's server/ssl/vacuula.cnf.
Used by scripts/prebuild.py (certs/ for self-built firmware) and
tools/make_settings.py (the settings partition). The web flasher makes the
same certificate in the browser.

Needs the 'cryptography' package; ensure_cryptography() installs it.
"""

import datetime
import subprocess
import sys

NEATO_NAMES = [".neatocloud.com", "*.neatocloud.com", "orbital.neatocloud.com", "vacuula.local"]


def ensure_cryptography(install_command=None):
    """Import 'cryptography', installing it first if it's missing."""
    try:
        import cryptography  # noqa: F401
        return
    except ImportError:
        pass
    print("[vacuula] installing the 'cryptography' Python package (one-off, for certificate generation)")
    if install_command:
        install_command()
    else:
        subprocess.check_call([sys.executable, "-m", "pip", "install", "--quiet", "cryptography"])


def make_certificate(hostname, bits=2048, days=3650):
    """A new key and self-signed certificate, as (cert_pem, key_pem) bytes.
    The key is unencrypted PKCS#8, which is what mbedTLS on the board reads."""
    from cryptography import x509
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import rsa
    from cryptography.x509.oid import NameOID

    key = rsa.generate_private_key(public_exponent=65537, key_size=bits)
    public_key = key.public_key()
    name = x509.Name([
        x509.NameAttribute(NameOID.ORGANIZATION_NAME, "Selfhosted, selfsigned Vacuula"),
        x509.NameAttribute(NameOID.ORGANIZATIONAL_UNIT_NAME, "Vacuula"),
        x509.NameAttribute(NameOID.COMMON_NAME, "Vacuula"),
    ])
    names = list(NEATO_NAMES)
    if hostname and hostname + ".local" not in names:
        names.append(hostname + ".local")
    now = datetime.datetime.now(datetime.timezone.utc)
    certificate = (
        x509.CertificateBuilder()
        .subject_name(name)
        .issuer_name(name)
        .public_key(public_key)
        .serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(days=1))
        .not_valid_after(now + datetime.timedelta(days=days))
        .add_extension(x509.SubjectKeyIdentifier.from_public_key(public_key), critical=False)
        .add_extension(x509.AuthorityKeyIdentifier.from_issuer_public_key(public_key), critical=False)
        .add_extension(x509.BasicConstraints(ca=True, path_length=None), critical=True)
        .add_extension(x509.KeyUsage(
            digital_signature=True, content_commitment=False, key_encipherment=False,
            data_encipherment=False, key_agreement=False, key_cert_sign=True, crl_sign=True,
            encipher_only=False, decipher_only=False), critical=True)
        .add_extension(x509.SubjectAlternativeName([x509.DNSName(entry) for entry in names]), critical=False)
        .sign(key, hashes.SHA256())
    )
    cert_pem = certificate.public_bytes(serialization.Encoding.PEM)
    key_pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8,
                                serialization.NoEncryption())
    return cert_pem, key_pem


def describe(cert_pem):
    """'SHA256 AB:CD:..., expires 2036-11-20, SANs ...' for a log line, or None."""
    try:
        from cryptography import x509
        from cryptography.hazmat.primitives import hashes
        certificate = x509.load_pem_x509_certificate(cert_pem)
        fingerprint = certificate.fingerprint(hashes.SHA256()).hex(":").upper()
        try:
            names = certificate.extensions.get_extension_for_class(
                x509.SubjectAlternativeName).value.get_values_for_type(x509.DNSName)
        except x509.ExtensionNotFound:
            names = []
        expires = getattr(certificate, "not_valid_after_utc", None) or certificate.not_valid_after
        return "SHA256 %s..., expires %s, SANs %s" % (fingerprint[:23], expires.date(), ", ".join(names))
    except Exception as error:  # noqa: BLE001
        return "could not inspect the certificate: %s" % error
