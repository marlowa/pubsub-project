Certificates for SequencerOperatorClientTest only, made with openssl and valid for a hundred years. They protect
nothing: the authority's key was deleted once they were signed, and no component of the venue trusts this authority.

- `authority.crt`: the test's certificate authority.
- `listener.crt`, `listener.key`: a stand-in sequencer's listener, naming localhost and 127.0.0.1, signed by it.
- `operator.crt`, `operator.key`: an operator's client certificate, signed by it.
- `impostor.crt`, `impostor.key`: a listener certificate the authority did not sign, which the client must refuse.
