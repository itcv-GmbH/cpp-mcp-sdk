# JWT test vectors: sources and licences

Vectors used by the JWV suites (`tests/auth_oauth_client_jwt_*_test.cpp`). Every other test key is
generated with OpenSSL when the test process starts; no private key of ours is stored here.

## RFC worked examples

| File | Source | Used by |
|---|---|---|
| `rfc7515-a2-rs256.json` | RFC 7515 Appendix A.2 (RS256): the compact token and the public JWK (`n`, `e`), copied from `.docs/requirements/ext-specs/rfc/rfc7515.txt` | `JWV-P-102`, `JWV-N-111` |
| `rfc7515-a2-private-key.pem` | The A.2 private JWK converted to PKCS#8 PEM (same PEM as `tests/auth_oauth_client_jose_test.cpp`). `JWV-P-102` proves it is the RFC key: it reproduces the RFC signature byte for byte. | `JWV-P-102` |
| `rfc7515-a3-es256.json` | RFC 7515 Appendix A.3 (ES256): token and public JWK. ECDSA is randomized, so this is a verification vector only. | `JWV-P-103` |
| `rfc7517-a1-public-keys.json` | RFC 7517 Appendix A.1, the example public JWK Set, verbatim | `JWV-P-105` |
| `rfc7517-a3-symmetric-keys.json` | RFC 7517 Appendix A.3, the example symmetric JWK Set, verbatim (negative: `kty` `oct` is never a verification key here) | `JWV-N-120` |

IETF Trust: code components of RFCs are licensed under the Revised BSD License (RFC text,
"Copyright Notice" section).

## Ported library test cases

Each upstream test file was read in full at the tag below before porting. Only cases that apply to
RS256/ES256 access-token verification were ported. HS256 upstream tokens are kept where their
structure is the point (they are refused before any key is used); where their claims are the point,
the claims are re-signed with an RS256 or ES256 key generated at test start. Each ported test case
is titled with the upstream test name; inverted and adapted expectations are commented at the
case. The files holding ported cases carry the upstream copyright line and MIT permission notice.

| Project | Tag (commit) | Licence | Upstream files read | Vector file | Test file |
|---|---|---|---|---|---|
| PyJWT | 2.15.1 (`7d5ef55e42ce42221f58dc49943e92ccad1fa66a`) | MIT, "Copyright (c) 2015-2022 José Padilla" | `tests/test_api_jws.py`, `tests/test_api_jwt.py`, `tests/test_algorithms.py`, `tests/test_jwks_client.py`, `tests/test_api_jwk.py` | `pyjwt-2.15.1.json` | `tests/auth_oauth_client_jwt_ported_pyjwt_test.cpp` |
| panva/jose | v6.2.19 (`575793c39156f4048ba8279006c6349f083a83cd`) | MIT, "Copyright (c) 2018 Filip Skokan" | `test/jwt/verify.test.ts`, `test/jws/restrictions.test.ts`, `test/jws/crit.test.ts`, `test/jwks/local.test.ts`, `test/util/base64url.test.ts` | `jose-6.2.19.json` | `tests/auth_oauth_client_jwt_ported_jose_test.cpp` |
| jwt-cpp | v0.7.3 (`f573f993c9a85cd919a430a5a7a2b7bbb9036a93`) | MIT, "Copyright (c) 2018 Dominik Thalhammer" | `tests/TokenTest.cpp`, `tests/JwksTest.cpp`, `tests/BaseTest.cpp`, `tests/Keys.cpp` (public keys only) | `jwt-cpp-0.7.3.json` | `tests/auth_oauth_client_jwt_ported_jwtcpp_test.cpp` |

### Which cases

**PyJWT** (85 cases, `JWV-P-500`..`515`, `JWV-N-500`..`568`):
- `test_api_jws.py`: alg not on the allowlist, missing segments, non-mapping header, alg none,
  case-sensitive alg, bad secret, header alg outside the JWK alg, no alg header, invalid
  header/payload/crypto padding, invalid header string, deeply nested header, non-canonical and
  embedded padding, invalid base64url padding segments, non-string kid, and the six `crit` cases.
  Inverted: `test_decode_accepts_padded_crypto_segment`, `test_decode_accepts_supported_crit_extension`.
- `test_api_jwt.py`: invalid and non-mapping payload, non-list and non-string `aud`, non-numeric
  `exp`/`iat`/`nbf` (including `Infinity`), expiration and not-before with and without leeway,
  audience and issuer matches and mismatches (including the partial issuer match), missing
  `iss`/`aud`/`exp`, `aud` null, non-string `sub`/`jti`/`iss`, subject mismatch, required `jti`.
  Inverted: `test_decode_works_if_iat_is_str_of_a_number`.
- `test_algorithms.py`: PEM public key as HMAC secret, invalid RSA signature, modified and
  wrong-length EC signatures, P-384 key for ES256.
- `test_jwks_client.py`: the Auth0 RS256 token and key set (a cross-implementation vector that
  verifies), missing `use`, `use` "enc", caching, refresh on an unknown `kid`, no match after the
  refresh, cooldown, refresh after the cooldown, concurrent misses, non-object response, cache
  expiry, failed refresh keeping the cache, non-HTTP schemes, HTTPS schemes (plain HTTP inverted),
  redirect refusal (adapted to cross-origin redirects), TLS verification failure, failed request.
- `test_api_jwk.py`: non-object members skipped, only non-object members, invalid component
  types, empty and non-list `keys`.
- Not ported: HMAC, PS*, ES384/512, EdDSA and detached-payload cases; option plumbing; `iat` in
  the future (no JWV rule refuses it).

**jose** (38 cases, `JWV-P-600`..`606`, `JWV-N-600`..`630`):
- `verify.test.ts`: payload must be an object, signature lengths (adapted to RS256/ES256),
  unparseable payload, algorithms option, `typ` verification, issuer and audience arrays, subject,
  non-numeric NumericDates, clock tolerance, `exp == now`, `nbf` in the future, unencoded payload
  with `crit`, `b64` without `crit`, signature before claims, required claims, invalid UTF-8.
- `restrictions.test.ts`: the 2040-bit and 2048-bit RSA keys (public halves only), DER-encoded
  ES256 signature.
- `crit.test.ts`: `crit` member checks, inherited property names, duplicate `crit` values.
- `local.test.ts`: invalid sets (member-level ones adapted to "skipped"), non-string `use`,
  `alg` and `kid`, malformed `key_ops`, candidate order, private keys.
- `base64url.test.ts`: characters outside the alphabet, no aliasing, accepted forms; padded and
  non-canonical forms inverted.
- Not ported: JWE, `maxTokenAge`, option validation and HMAC-only cases.

**jwt-cpp** (16 cases, `JWV-P-700`..`703`, `JWV-N-700`..`711`):
- `TokenTest.cpp`: `MissingDot`, `InvalidChar`, `InvalidJSON`, `VerifyTokenWrongAlgorithm`,
  `VerifyTokenNoneFail`, `VerifyTokenRS256` and `VerifyTokenES256` (upstream tokens verify with the
  upstream public keys), `VerifyTokenRS256Fail`, `VerifyTokenES256Fail`, `VerifyFail` (re-signed
  with RS256), `ThrowInvalidKeyLength`.
- `JwksTest.cpp`: `OneKeyParse` (malformed input), `MultiKeysParse`, `Missingx5c`.
- `BaseTest.cpp`: `Base64DecodeURL`, as documentation of the `%3d` class only.
- Not ported: the `exp`/`nbf` tests (no boundary case; upstream accepts `exp == now`), and every
  algorithm other than RS256/ES256.
