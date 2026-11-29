#!/usr/bin/env python3
"""Check frozen USB-Management/1 vectors against the production endpoint."""
import json
import struct
import subprocess
import sys
from pathlib import Path

driver, fixture = sys.argv[1:]
vectors = json.loads(Path(fixture).read_text())
hello = vectors["hello"]
payload = hello["payload_utf8"].encode("utf-8")
assert json.loads(payload) == hello["payload"]
header = bytes.fromhex(hello["header_hex"])
assert header == b"UMP1" + struct.pack(">I", len(payload))
response = subprocess.run([driver], input=header + payload, capture_output=True,
                          check=True, timeout=5).stdout
assert response[:4] == b"UMP1"
assert struct.unpack(">I", response[4:8])[0] == len(response) - 8
reply = json.loads(response[8:])
assert set(reply) == {"schema", "id", "status", "session", "target", "body",
                      "etag", "delivery_required"}
assert reply["schema"] == "usb-management/1" and reply["id"] == 1
assert reply["status"] == 200 and reply["delivery_required"] is False
assert json.loads(reply["body"])["schema"] == "usb-management-discovery/1"
for refusal in vectors["refusals"]:
    payload = json.dumps(refusal["payload"], separators=(",", ":")).encode()
    wire = b"UMP1" + struct.pack(">I", len(payload)) + payload
    response = subprocess.run([driver], input=wire, capture_output=True,
                              check=True, timeout=5).stdout
    assert not response, refusal["description"]
print("USB-Management/1 frozen vectors pass production endpoint")

# Exercise the independently versioned physical USB owner via real UMP1 framing.
import hashlib
import hmac

def canonical(value):
    return json.dumps(value, separators=(",", ":")).encode("ascii")

with subprocess.Popen([driver], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as process:
    def exchange(document):
        data = canonical(document)
        process.stdin.write(b"UMP1" + struct.pack(">I", len(data)) + data)
        process.stdin.flush()
        frame = process.stdout.read(8)
        assert len(frame) == 8 and frame[:4] == b"UMP1"
        return json.loads(process.stdout.read(struct.unpack(">I", frame[4:])[0]))

    connected = exchange(hello["payload"])
    target = connected["target"]
    pico, boot = target["device_id"], target["boot_id"]
    outer = dict(schema="usb-management/1", session=connected["session"], target=target)
    sequence = 1

    def request(operation, body):
        global sequence
        sequence += 1
        response = exchange(dict(outer, id=sequence, operation="request", method="POST",
                                 path="/api/usb/v1/history-enrollment/" + operation,
                                 body=canonical(body).decode(), if_match=""))
        assert response["delivery_required"]
        assert exchange(dict(outer, id=sequence, operation="ack"))["status"] == 200
        return response["status"], json.loads(response["body"])

    family = "wsprry-history-enrollment/1"
    pi, assignment, operation = "1" * 32, "2" * 32, "3" * 32
    challenge, key = "4" * 64, "5" * 64
    status_request = [family, "status", pico, boot, challenge]
    code, blank = request("status", status_request)
    assert code == 200 and blank[5] == "blank" and blank[14] is None
    install = [family, "install", pico, boot, blank[4], blank[13], operation, pi, assignment,
               "1", key, "192.0.2.2", 514, "field", b"Fixture LAN".hex()]
    assert request("install", install)[0] == 200
    assert request("install", install)[0] == 409
    code, status = request("status", status_request)
    assert code == 200 and status[5] == "installed" and status[10] == "0000000000000001"
    assert status[6:10] == [pi, assignment, "1", operation]
    assert status[11:13] == [boot, challenge]
    expected = hmac.new(bytes.fromhex(key),
                        b"wsprry-history-enrollment/1 installed\0" + canonical(status[:-1]),
                        hashlib.sha256).hexdigest()
    assert status[14] == expected
    install[5] = status[13]
    assert request("install", install)[0] == 200
    code, status = request("status", status_request)
    assert code == 200
    retire = [family, "retire", pico, boot, status[4], status[13], "6" * 32, pi, assignment, "1"]
    assert request("retire", retire)[1][5] == "blank"
    assert request("install", install)[0] == 409
    assert request("status", status_request)[1][5] == "blank"
    process.stdin.close()
    assert process.wait(timeout=5) == 0

print("Physical USB History enrollment, nonce/revision replay refusal, and signed Status passed")
