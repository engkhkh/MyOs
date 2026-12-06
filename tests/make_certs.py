#!/usr/bin/env python3
"""Make a test certificate authority and server certificates for the https tests.

  make_certs.py <out dir> [host]
writes: root.pem (the test root, to trust), and for each case <case>.key / <case>.pem
(the server certificate followed by its chain):
  rsa      RSA-2048 leaf <- P-384 intermediate <- test root (RSA-2048)
  ec256    P-256 leaf signed straight by the root
  ec384    P-384 leaf <- P-384 intermediate
  expired  valid only in 2020
  wronghost  for other.test
  untrusted  from a root nobody trusts
These are for tests only: never put root.pem on a real system."""
import datetime, os, sys
from cryptography import x509
from cryptography.x509.oid import NameOID
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa, ec

out = sys.argv[1]; host = sys.argv[2] if len(sys.argv) > 2 else 'myos.test'
os.makedirs(out, exist_ok=True)
now = datetime.datetime.now(datetime.timezone.utc)

def name(cn, org='MyOS Test'):
    return x509.Name([x509.NameAttribute(NameOID.ORGANIZATION_NAME, org), x509.NameAttribute(NameOID.COMMON_NAME, cn)])

def cert(subject, key, issuer, issuer_key, ca, dns=None, start=None, end=None, h=hashes.SHA256()):
    b = (x509.CertificateBuilder().subject_name(subject).issuer_name(issuer).public_key(key.public_key())
         .serial_number(x509.random_serial_number())
         .not_valid_before(start or now - datetime.timedelta(days=1))
         .not_valid_after(end or now + datetime.timedelta(days=365))
         .add_extension(x509.BasicConstraints(ca=ca, path_length=None), critical=True))
    if dns: b = b.add_extension(x509.SubjectAlternativeName([x509.DNSName(d) for d in dns]), critical=False)
    return b.sign(issuer_key, h)

def pem(c): return c.public_bytes(serialization.Encoding.PEM)
def save_key(k, path):
    open(path, 'wb').write(k.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))

root_k = rsa.generate_private_key(public_exponent=65537, key_size=2048)
root = cert(name('MyOS Test Root'), root_k, name('MyOS Test Root'), root_k, True)
open(out + '/root.pem', 'wb').write(pem(root))
mid_k = ec.generate_private_key(ec.SECP384R1())
mid = cert(name('MyOS Test Intermediate'), mid_k, root.subject, root_k, True)
other_k = rsa.generate_private_key(public_exponent=65537, key_size=2048)
other = cert(name('Nobody Trusts Me', 'Unknown CA'), other_k, name('Nobody Trusts Me', 'Unknown CA'), other_k, True)

def leaf(case, key, issuer, ikey, chain, dns=(host, '*.' + host), **kw):
    c = cert(name(dns[0]), key, issuer.subject, ikey, False, dns=list(dns), **kw)
    save_key(key, '%s/%s.key' % (out, case))
    open('%s/%s.pem' % (out, case), 'wb').write(pem(c) + b''.join(pem(x) for x in chain))   # leaf, then its chain
    open('%s/%s.chain.pem' % (out, case), 'wb').write(b''.join(pem(x) for x in chain))

leaf('rsa', rsa.generate_private_key(public_exponent=65537, key_size=2048), mid, mid_k, [mid], h=hashes.SHA384())
leaf('ec256', ec.generate_private_key(ec.SECP256R1()), root, root_k, [])
leaf('ec384', ec.generate_private_key(ec.SECP384R1()), mid, mid_k, [mid], h=hashes.SHA384())
leaf('expired', ec.generate_private_key(ec.SECP256R1()), root, root_k, [],
     start=datetime.datetime(2020, 1, 1, tzinfo=datetime.timezone.utc), end=datetime.datetime(2020, 12, 31, tzinfo=datetime.timezone.utc))
leaf('wronghost', ec.generate_private_key(ec.SECP256R1()), root, root_k, [], dns=('other.test',))
leaf('untrusted', ec.generate_private_key(ec.SECP256R1()), other, other_k, [other])
# OCSP answers about the ec256 leaf (issued straight by the root), for s_server -status_file
from cryptography.x509 import ocsp, load_pem_x509_certificate
from cryptography.x509.oid import ExtendedKeyUsageOID
leaf_ec = load_pem_x509_certificate(open(out + '/ec256.pem', 'rb').read())
def answer(name, status, signer_cert, signer_key, this=None, nxt=None, certs=None, h=hashes.SHA1()):
    b = ocsp.OCSPResponseBuilder().add_response(
        cert=leaf_ec, issuer=root, algorithm=h, cert_status=status,
        this_update=this or now - datetime.timedelta(hours=1), next_update=nxt or now + datetime.timedelta(days=3),
        revocation_time=now - datetime.timedelta(days=2) if status == ocsp.OCSPCertStatus.REVOKED else None,
        revocation_reason=None).responder_id(ocsp.OCSPResponderEncoding.HASH, signer_cert)
    if certs: b = b.certificates(certs)
    open('%s/ocsp_%s.der' % (out, name), 'wb').write(b.sign(signer_key, hashes.SHA256()).public_bytes(serialization.Encoding.DER))
answer('good', ocsp.OCSPCertStatus.GOOD, root, root_k)
answer('good_sha256id', ocsp.OCSPCertStatus.GOOD, root, root_k, h=hashes.SHA256())
answer('revoked', ocsp.OCSPCertStatus.REVOKED, root, root_k)
answer('unknown', ocsp.OCSPCertStatus.UNKNOWN, root, root_k)
answer('stale', ocsp.OCSPCertStatus.REVOKED, root, root_k, this=now - datetime.timedelta(days=20), nxt=now - datetime.timedelta(days=10))
answer('forged', ocsp.OCSPCertStatus.REVOKED, other, other_k)            # "revoked", but signed by a stranger: ignored
resp_k = ec.generate_private_key(ec.SECP256R1())
resp = (x509.CertificateBuilder().subject_name(name('MyOS Test OCSP responder')).issuer_name(root.subject)
        .public_key(resp_k.public_key()).serial_number(x509.random_serial_number())
        .not_valid_before(now - datetime.timedelta(days=1)).not_valid_after(now + datetime.timedelta(days=30))
        .add_extension(x509.ExtendedKeyUsage([ExtendedKeyUsageOID.OCSP_SIGNING]), critical=False).sign(root_k, hashes.SHA256()))
answer('delegated_revoked', ocsp.OCSPCertStatus.REVOKED, resp, resp_k, certs=[resp])
import hashlib
open(out + '/revoked.txt', 'w').write('# test: the ec256 leaf is revoked\n' + hashlib.sha256(leaf_ec.public_bytes(serialization.Encoding.DER)).hexdigest() + '\n')
# a separate leaf for the QEMU test of the revoked list
leaf('revokedleaf', ec.generate_private_key(ec.SECP256R1()), root, root_k, [])
rl = load_pem_x509_certificate(open(out + '/revokedleaf.pem', 'rb').read())
open(out + '/revoked_qemu.txt', 'w').write('# MyOS test disk: revoked.myos.test\n' + ':'.join('%02X' % b for b in hashlib.sha256(rl.public_bytes(serialization.Encoding.DER)).digest()) + '\n')
print('certificates in', out)
