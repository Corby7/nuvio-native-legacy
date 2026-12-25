cacert.pem is Mozilla's list of root certificates, unmodified from the PyPI
package certifi 2026.11.20 (MPL 2.0). net.c checks the account services against
it (see "WHO THE SERVER IS"). Refresh it from a newer certifi now and then:

  pip download certifi --no-deps -d /tmp/certifi && unzip -p /tmp/certifi/*.whl certifi/cacert.pem > deploy/app/art/tls/cacert.pem
