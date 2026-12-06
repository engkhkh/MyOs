#!/usr/bin/env python3
"""An https test server for MyOS's Web browser (TLS 1.3 only, port 443).

  httpsserver.py <site dir> <certs dir (from make_certs.py)> <log file>
The certificate depends on the name the browser asks for (SNI):
  myos.test, www.myos.test   RSA leaf <- P-384 intermediate <- test root
  ec.myos.test               ECDSA P-256 leaf <- test root
  expired.myos.test          expired in 2020
  other.myos.test            a certificate for other.test
  untrusted.myos.test        from an authority MyOS doesn't trust
  revoked.myos.test          a good certificate that the test disk lists as revoked
  port 8443: any name, only TLS 1.2 (ECDSA P-256 certificate) - an older server
Each request is logged as "GET <host> <path>"; failed handshakes as "TLS-FAIL <host> <reason>"."""
import http.server, os, ssl, sys, threading

site, certs, log = sys.argv[1], sys.argv[2], os.path.abspath(sys.argv[3])
os.chdir(site)
lock = threading.Lock()
def write_log(line):
    with lock: open(log, 'a').write(line + '\n')

def ctx_for(case, tls12=False):
    c = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    c.minimum_version = ssl.TLSVersion.TLSv1_2 if tls12 else ssl.TLSVersion.TLSv1_3
    if tls12: c.maximum_version = ssl.TLSVersion.TLSv1_2
    c.load_cert_chain('%s/%s.pem' % (certs, case), '%s/%s.key' % (certs, case))   # sends the chain too
    return c
cases = {'myos.test': 'rsa', 'www.myos.test': 'rsa', 'ec.myos.test': 'ec256', 'expired.myos.test': 'expired',
         'other.myos.test': 'wronghost', 'untrusted.myos.test': 'untrusted', 'revoked.myos.test': 'revokedleaf'}
ctxs = {name: ctx_for(case) for name, case in cases.items()}
main = ctx_for('rsa')
old = ctx_for('ec256', tls12=True)
def pick(sock, name, _):
    sock.context = ctxs.get(name or '', main)
    sock.myos_name = name
main.sni_callback = pick

class H(http.server.SimpleHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def setup(self):
        try:
            self.request.do_handshake()
        except Exception as e:
            write_log('TLS-FAIL %s %s' % (getattr(self.request, 'myos_name', '?'), e.__class__.__name__))
            self.request.close(); raise
        super().setup()
    def do_GET(self):
        write_log('GET %s %s port=%d' % (self.headers.get('Host', '?'), self.path, self.server.server_address[1]))
        self.close_connection = True
        return super().do_GET()
    def log_message(self, f, *a): pass
    def handle_one_request(self):
        try: super().handle_one_request()
        except Exception: self.close_connection = True

class S(http.server.ThreadingHTTPServer):
    ctx = main
    def get_request(self):
        s, a = self.socket.accept()
        return self.ctx.wrap_socket(s, server_side=True, do_handshake_on_connect=False), a
    def handle_error(self, request, client_address): pass
class Old(S): ctx = old
threading.Thread(target=Old(('127.0.0.1', 8443), H).serve_forever, daemon=True).start()
S(('127.0.0.1', 443), H).serve_forever()
