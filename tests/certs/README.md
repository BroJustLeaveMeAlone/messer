# Test certificates

For the TLS tests (`tests/programs/net_tls*.msr`) only, on this computer:

- `ca.pem`: a test certificate authority, "Messer test CA". Its private key was
  deleted after signing, so nothing else can be signed with it.
- `server.pem` / `server.key`: a certificate for `localhost`, signed by the
  test CA, and its private key (EC P-256, valid until 2056).

Nothing trusts the test CA unless a program names it (`ca_file="tests/certs/ca.pem"`),
so these files can't be used to pretend to be any real site.
