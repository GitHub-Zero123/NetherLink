"""Read the sample's v1 signer metadata. This is not APK signature verification."""


def signature_hash(der):
    """Android Signature.hashCode uses Java Arrays.hashCode(byte[])."""
    result = 1
    for byte in memoryview(der).cast("b"):
        result = (31 * result + byte) & 0xFFFFFFFF
    return result


def package_hash(apk):
    from asn1crypto import cms

    blocks = [
        i
        for i in apk.infolist()
        if i.filename.startswith("META-INF/") and i.filename.upper().endswith((".RSA", ".DSA", ".EC"))
    ]
    if not blocks:
        raise RuntimeError("no v1 signer metadata")
    result = 0
    for info in blocks:
        if info.file_size > 1 << 20:
            raise RuntimeError("oversized signer metadata")
        signed = cms.ContentInfo.load(apk.read(info))["content"]
        if not signed["signer_infos"]:
            raise RuntimeError("missing signer")
        for signer in signed["signer_infos"]:
            sid = signer["sid"]
            if sid.name != "issuer_and_serial_number":
                raise RuntimeError("unsupported signer identifier")
            issuer = sid.chosen["issuer"]
            serial = sid.chosen["serial_number"].native
            cert = next(
                (
                    c.chosen
                    for c in signed["certificates"]
                    if c.name == "certificate"
                    and c.chosen.serial_number == serial
                    and c.chosen.issuer == issuer
                ),
                None,
            )
            if cert is None:
                raise RuntimeError("missing signer certificate")
            result ^= signature_hash(cert.dump())
    return result
