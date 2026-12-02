"""Emit independent, canonical History/1 RF correction and ACK vectors as JSON."""
import hashlib
import hmac
import json

KEY = bytes(range(32))
VERSION = "wsprry-history-udp/1"
HEADER = [VERSION, "completion", *(str(i) * 32 for i in range(1, 5)),
          "0000000000000002", "1", "17"]
BODY = ["wspr", "0000000000000015", "18ec8f61a792ca00", "000000012a05f200",
        "0000001ae9d1f200", 2, 1, 2, "ABC/AB1CDE", "RR99XX", 60,
        "116a5291b8efd", 144488000, None, 2]


def signed(record, direction):
    unsigned = json.dumps(record, separators=(",", ":"))
    domain = f"{VERSION} {direction}".encode("ascii")
    tag = hmac.digest(KEY, domain + b"\0" + unsigned.encode("ascii"), "sha256").hex()
    return {"unsigned": unsigned, "signed": unsigned[:-1] + ',"' + tag + '"]'}


def vector(code, expected):
    completion = signed(HEADER + [BODY + [code]], "pico-to-pi")
    result = {"code": code, "expected": expected, **completion}
    if expected != "reject":
        digest = hashlib.sha256(completion["unsigned"].encode("ascii")).hexdigest()
        ack = HEADER.copy()
        ack[1] = "ack"
        result["ack"] = signed(ack + [["completion", digest]], "pi-to-pico")["signed"]
    return result


if __name__ == "__main__":
    cases = [
        ("u", [None, None, None, None]),
        ("e186a0", ["direct", None, 0, None]),
        ("E1869f", ["si5351", None, -1, None]),
        ("m186a0", ["direct", "manual", 0, 0]),
        ("M1869f", ["si5351", "manual", -1, -1]),
        ("p1d8a818a88", ["direct", "pps", 21000, 1000]),
        ("P13a7418894", ["si5351", "pps", -19500, 500]),
        ("x", "reject"), ("M186A0", "reject"), ("e30d41", "reject"),
        ("p186a0", "reject"), ("m186a0186a0", "reject"), ("u00000", "reject"),
    ]
    print(json.dumps({"public_key": KEY.hex(), "vectors": [vector(*c) for c in cases]}, indent=2))
