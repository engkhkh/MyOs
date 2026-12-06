#!/usr/bin/env python3
"""Run MyOS's TLS 1.3 client (apps/tls.c, built for the PC) against OpenSSL's s_server.

Good cases must connect and download; bad ones must be refused with the right reason.
Usage: python3 tests/tls_test.py"""
import datetime, os, socket, subprocess, sys, tempfile, time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..')
W = tempfile.mkdtemp()
subprocess.check_call([sys.executable, HERE + '/make_certs.py', W], stdout=subprocess.DEVNULL)
CLI = W + '/tls_cli'
subprocess.check_call(['gcc', '-O2', '-w', '-o', CLI, HERE + '/tls_cli.c', ROOT + '/apps/tls.c', ROOT + '/apps/x509.c', ROOT + '/apps/crypto.c'])
today = datetime.datetime.now(datetime.timezone.utc).strftime('%Y%m%d')
results = []; port = [44300]

def check(name, ok, detail=''):
    results.append(ok)
    print(('PASS ' if ok else 'FAIL ') + name + ('' if ok else '  ' + str(detail)[:300]))

def free_port():
    """a port nothing else is listening on (a fixed number once hit another server mid-run)"""
    s = socket.socket(); s.bind(('127.0.0.1', 0)); n = s.getsockname()[1]; s.close(); return n

def run(case, extra=(), host='myos.test', roots=None, date=today, env=None):
    port[0] = free_port()
    srv = subprocess.Popen(['openssl', 's_server', '-accept', str(port[0]), '-cert', '%s/%s.pem' % (W, case),
                            '-key', '%s/%s.key' % (W, case), '-www', '-quiet'] +
                           (['-cert_chain', '%s/%s.chain.pem' % (W, case)] if os.path.getsize('%s/%s.chain.pem' % (W, case)) else []) + list(extra),
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.4)
    try:
        r = subprocess.run([CLI, roots or W + '/root.pem', host, str(port[0]), date], capture_output=True, timeout=60,
                           env=dict(os.environ, **(env or {})))
        return r.stdout.decode('utf-8', 'replace')
    finally:
        srv.kill(); srv.wait()

for case, extra, label in (('rsa', ['-ciphersuites', 'TLS_AES_128_GCM_SHA256'], 'RSA key (PSS) + P-384 intermediate, AES-128-GCM'),
                           ('rsa', ['-ciphersuites', 'TLS_CHACHA20_POLY1305_SHA256'], 'RSA key, ChaCha20-Poly1305'),
                           ('ec256', [], 'ECDSA P-256 key signed by an RSA root'),
                           ('ec384', ['-ciphersuites', 'TLS_CHACHA20_POLY1305_SHA256'], 'ECDSA P-384 key + P-384 intermediate')):
    out = run(case, extra)
    check('connects: ' + label, out.startswith('OK TLS 1.3') and 'HTTP/1.0 200' in out and 'Protocol  : TLSv1.3' in out, out)

out = run('ec256', host='www.myos.test')
check('a wildcard certificate (*.myos.test) works for www.myos.test', out.startswith('OK'), out)
out = run('ec256', host='a.b.myos.test')
check('...but not for a.b.myos.test', out.startswith('ERR') and 'different name' in out, out)
out = run('wronghost')
check('refused: certificate for another name', out.startswith('ERR') and 'different name' in out, out)
out = run('expired')
check('refused: expired certificate', out.startswith('ERR') and 'expired on 2020-12-31' in out, out)
out = run('untrusted')
check('refused: issued by an unknown authority', out.startswith('ERR') and 'not issued by an authority MyOS trusts' in out, out)
out = run('rsa', roots='/etc/ssl/certs/ca-certificates.crt')
check('refused: the test root is not in the real root list', out.startswith('ERR') and 'not issued by' in out, out)
# v3.2: TLS 1.2 for older servers, and P-256 when a server has no X25519
for case, extra, label in (('rsa', ['-no_tls1_3', '-cipher', 'ECDHE-RSA-AES128-GCM-SHA256'], 'TLS 1.2: RSA key, ECDHE + AES-128-GCM'),
                           ('rsa', ['-no_tls1_3', '-cipher', 'ECDHE-RSA-CHACHA20-POLY1305'], 'TLS 1.2: RSA key, ChaCha20-Poly1305'),
                           ('ec256', ['-no_tls1_3', '-cipher', 'ECDHE-ECDSA-AES128-GCM-SHA256'], 'TLS 1.2: ECDSA P-256 key, AES-128-GCM'),
                           ('ec384', ['-no_tls1_3', '-cipher', 'ECDHE-ECDSA-CHACHA20-POLY1305'], 'TLS 1.2: ECDSA P-384 key, ChaCha20'),
                           ('ec256', ['-no_tls1_3', '-groups', 'P-256'], 'TLS 1.2 with a P-256 key exchange'),
                           ('rsa', ['-no_tls1_3', '-sigalgs', 'RSA+SHA256'], 'TLS 1.2: RSA PKCS#1 signature on the key exchange'),
                           ('ec256', ['-groups', 'P-256'], 'TLS 1.3: server without X25519 -> retry with P-256 (HelloRetryRequest)')):
    out = run(case, extra)
    want = 'TLSv1.3' if 'TLS 1.3' in label else 'TLSv1.2'
    check('connects: ' + label, out.startswith('OK TLS') and 'HTTP/1.0 200' in out and ('Protocol  : ' + want) in out, out)
out = run('ec256', ['-no_tls1_3', '-no_tls1_2'])
check('refused clearly: a server with only TLS 1.1 or older', out.startswith('ERR') and ('1.1 or older' in out or 'versions' in out), out)
out = run('ec256', ['-no_tls1_3', '-cipher', 'AES128-SHA'])
check('refused: a TLS 1.2 server without ECDHE (no forward secrecy)', out.startswith('ERR'), out)
out = run('ec256', ['-groups', 'X448'])
check('refused clearly: a server with neither X25519 nor P-256 (only X448)', out.startswith('ERR') and 'key exchange' in out, out)
out = run('expired', ['-no_tls1_3'])
check('TLS 1.2: an expired certificate is refused too', out.startswith('ERR') and 'expired' in out, out)

# v3.5: revocation - OCSP answers stapled by the server, and MyOS's own list of revoked certificates
for name, extra, want, label in (
        ('good', [], 'not revoked', 'OCSP "good" stapled (TLS 1.3): connects, says "not revoked"'),
        ('good_sha256id', ['-no_tls1_3'], 'not revoked', 'OCSP "good" stapled over TLS 1.2 (CertificateStatus), SHA-256 certificate ID'),
        ('revoked', [], 'ERR', 'OCSP "revoked" stapled (TLS 1.3): refused'),
        ('revoked', ['-no_tls1_3'], 'ERR', 'OCSP "revoked" stapled over TLS 1.2: refused'),
        ('delegated_revoked', [], 'ERR', 'OCSP "revoked" from a responder the issuer appointed: refused'),
        ('forged', [], 'OK', 'a "revoked" answer signed by a stranger is ignored (no false alarm)'),
        ('stale', [], 'OK', 'an out-of-date "revoked" answer is ignored'),
        ('unknown', [], 'OK', 'an "unknown" answer is ignored')):
    out = run('ec256', ['-status_file', W + '/ocsp_%s.der' % name] + extra)
    if want == 'ERR': ok = out.startswith('ERR') and 'revoked by the authority' in out
    elif want == 'OK': ok = out.startswith('OK') and 'not revoked' not in out
    else: ok = out.startswith('OK') and want in out
    check(label, ok, out)
out = run('ec256', env={'MYOS_REVOKED': W + '/revoked.txt'})
check('a certificate on the revoked list (C:\\System\\revoked.txt) is refused', out.startswith('ERR') and 'list of revoked' in out, out)
out = run('rsa', env={'MYOS_REVOKED': W + '/revoked.txt'})
check('...and other certificates are not affected', out.startswith('OK'), out)

# a man in the middle: the leaf of one case served with the key of another
port[0] = free_port()
srv = subprocess.Popen(['openssl', 's_server', '-accept', str(port[0]), '-cert', W + '/ec256.pem', '-key', W + '/expired.key', '-www', '-quiet'],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.4)
r = subprocess.run([CLI, W + '/root.pem', 'myos.test', str(port[0]), today], capture_output=True, timeout=60).stdout.decode()
srv.kill()
check('refused: a server without the certificate\'s key (CertificateVerify)', not r.startswith('OK'), r)

# the real root list
r = subprocess.run([CLI, '/etc/ssl/certs/ca-certificates.crt', 'x', '1', today], capture_output=True).stderr.decode()
n = int(r.split('roots:')[1].split()[0]); total = open('/etc/ssl/certs/ca-certificates.crt').read().count('BEGIN CERTIFICATE')
check('reads every root in the system list (%d of %d)' % (n, total), n == total, r)

print('%d of %d TLS checks passed' % (sum(results), len(results)))
sys.exit(0 if all(results) else 1)
