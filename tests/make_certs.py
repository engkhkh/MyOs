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
print('certificates in', out)
