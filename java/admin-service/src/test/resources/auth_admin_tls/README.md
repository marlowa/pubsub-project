Certificates for AuthServiceClientTest only, made with openssl and valid for a hundred years. They protect nothing: the
authority's key was deleted once they were signed, and no component of the venue trusts this authority.

- `authority.crt`: the test's certificate authority, standing in for the operator's certificate authority.
- `service.crt`, `service.key`: a stand-in authentication service's listener for administration, naming localhost and
  127.0.0.1, signed by it.
- `service_named_elsewhere.crt`: the same key, signed by the same authority, but naming only elsewhere.example, which
  the client must refuse when it connects to 127.0.0.1.
- `operator.crt`, `operator.key`: an operator's client certificate, signed by it.
- `stranger.crt`, `stranger.key`: a self-signed certificate the authority did not sign, which each side must refuse.
