"""Small, verify-only adapter for the java.security calls made during startup."""

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa, utils


class Verifier:
    def __init__(self):
        self.key = None
        self.digest = None

    def init_verify(self, der: bytes):
        key = serialization.load_der_public_key(der)
        if not isinstance(key, rsa.RSAPublicKey):
            raise TypeError("expected RSA public key")
        self.key = key
        self.digest = hashes.Hash(hashes.SHA256())

    def update(self, data: bytes):
        if self.digest is None:
            raise ValueError("missing initVerify")
        self.digest.update(data)

    def verify(self, signature: bytes):
        if self.key is None:
            raise ValueError("missing initVerify")
        digest = self.digest.finalize()
        self.digest = hashes.Hash(hashes.SHA256())
        try:
            self.key.verify(signature, digest, padding.PKCS1v15(), utils.Prehashed(hashes.SHA256()))
        except InvalidSignature:
            return False
        return True
