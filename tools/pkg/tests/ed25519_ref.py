# ed25519_ref.py N - print N random Ed25519 test vectors "seed pub msg sig" (hex; msg "-" if
# empty) made with the host's reference implementation (Python `cryptography`, OpenSSL
# underneath), for tools/pkg/test_pkg --vectors. Run with python3 -I.
import os, sys
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey
from cryptography.hazmat.primitives import serialization as s
n = int(sys.argv[1]) if len(sys.argv) > 1 else 1000
for i in range(n):
    seed = os.urandom(32)
    # lengths: all small ones, then random up to 4 KiB (crosses SHA-512 block boundaries)
    ml = i if i < 300 else int.from_bytes(os.urandom(2), 'little') % 4096
    msg = os.urandom(ml)
    k = Ed25519PrivateKey.from_private_bytes(seed)
    pub = k.public_key().public_bytes(s.Encoding.Raw, s.PublicFormat.Raw)
    print(seed.hex(), pub.hex(), msg.hex() or '-', k.sign(msg).hex())
