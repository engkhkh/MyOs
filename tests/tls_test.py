#!/usr/bin/env python3
"""Run MyOS's TLS 1.3 client (apps/tls.c, built for the PC) against OpenSSL's s_server.

Good cases must connect and download; bad ones must be refused with the right reason.
Usage: python3 tests/tls_test.py"""
import datetime, os, subprocess, sys, tempfile, time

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

def run(case, extra=(), host='myos.test', roots=None, date=today):
    port[0] += 1
    srv = subprocess.Popen(['openssl', 's_server', '-accept', str(port[0]), '-cert', '%s/%s.pem' % (W, case),
                            '-key', '%s/%s.key' % (W, case), '-www', '-quiet'] +
                           (['-cert_chain', '%s/%s.chain.pem' % (W, case)] if os.path.getsize('%s/%s.chain.pem' % (W, case)) else []) + list(extra),
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.4)
    try:
        r = subprocess.run([CLI, roots or W + '/root.pem', host, str(port[0]), date], capture_output=True, timeout=60)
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
out = run('ec256', ['-no_tls1_3'])
check('refused clearly: a server with only TLS 1.2', out.startswith('ERR') and ('older TLS' in out or 'TLS 1.3' in out), out)
out = run('ec256', ['-groups', 'P-256'])
check('refused clearly: a server without X25519', out.startswith('ERR') and 'X25519' in out or 'key exchange' in out, out)

# a man in the middle: the leaf of one case served with the key of another
port[0] += 1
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
