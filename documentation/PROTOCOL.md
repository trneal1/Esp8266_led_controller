# WS2812 TCP LED Controller — Protocol Reference

## Transport

- Connect a TCP socket to the ESP8266's IP address on port **7777**
- All messages (requests and responses) are **newline-terminated JSON** (`\n`)
- A single connection can carry any number of request/response pairs
- Only one client may be connected at a time; a new connection drops the previous one
- Each request produces **exactly one response line**

---

## Request fields

| Field         | Type    | Required in          | Description |
|---------------|---------|----------------------|-------------|
| `"led"`       | integer | all modes            | LED index, 0-based |
| `"mode"`      | string  | optional             | `"replace"` (default) or `"update"` |
| `"sequences"` | object  | replace; opt. update | Named sequence definitions |
| `"root"`      | string  | replace; opt. update | Which sequence this LED runs |
| `"restart"`   | boolean | update only          | Jump to frame 0 after update (default `false`) |

---

## Modes

### `"replace"` — full replacement (default)

Clears the LED's sequence library, loads everything fresh, and restarts
playback from frame 0.

**Required:** `"led"`, `"root"`, `"sequences"`

```json
{
  "led": 0,
  "root": "blink",
  "sequences": {
    "blink": {
      "steps": [
        { "rgb": [255, 0, 0], "hold": 500 },
        { "rgb": [0,   0, 0], "hold": 500 }
      ]
    }
  }
}
```

**Response on success:**
```json
{"status":"ok","led":0,"message":"replaced: 1 seq(s), root='blink', 2 frame(s)"}
```

---

### `"update"` — live modification

Merges changes into the currently running sequence without stopping it.
At least one of `"sequences"`, `"root"`, or `"restart"` must be present.

**Required:** `"led"`, `"mode"`  
**Optional:** `"sequences"`, `"root"`, `"restart"`

- `"sequences"` — each named entry is added (if new) or replaced (if it
  already exists); sequences not mentioned are kept unchanged
- `"root"` — switches the root sequence; the new root must already exist
  in the library (either pre-existing or included in this message)
- `"restart": true` — resets playback to frame 0 after the update;
  default `false` continues from the current position

```json
{
  "mode": "update",
  "led": 0,
  "sequences": {
    "blink": {
      "steps": [
        { "rgb": [0, 255, 0], "hold": 200 },
        { "rgb": [0,   0, 0], "hold": 200 }
      ]
    }
  }
}
```

**Response on success:**
```json
{"status":"ok","led":0,"message":"updated: 1 seq(s), root='blink', 2 frame(s), continued"}
```

With `"restart": true` the message field ends with `"restarted"` instead
of `"continued"`.

---

## Sequence definitions

The `"sequences"` object maps names to sequence objects:

```json
"sequences": {
  "<name>": {
    "steps": [ <step>, <step>, ... ]
  }
}
```

Sequence names are **local to each LED** — two LEDs can each define a
sequence called `"blink"` with different content.

### Step types

#### Color step
```json
{ "rgb": [R, G, B], "hold": <ms> }
```

| Field   | Type             | Description |
|---------|------------------|-------------|
| `"rgb"` | array of 3 ints  | Red, Green, Blue — each 0–255 |
| `"hold"`| integer (ms)     | How long to show this color. **0 = freeze forever** — the LED stops advancing after this step |

#### Sub-sequence step
```json
{ "seq": "<name>", "repeat": <count> }
```

| Field      | Type    | Description |
|------------|---------|-------------|
| `"seq"`    | string  | Name of another sequence in this LED's library |
| `"repeat"` | integer | How many times to run that sequence. `-1` is treated as `1`; use the playlist's natural loop for indefinite repetition |

Sequences can be nested to any depth. The engine flattens them into a
linear playlist at load time, capped at **1024 frames** per LED.

---

## Response messages

Every request receives exactly one response line on the same TCP connection.

### Success

```
{"status":"ok","led":<n>,"message":"<detail>"}
```

The `"message"` field describes what was applied:

| Situation | Example message |
|-----------|-----------------|
| Replace applied | `"replaced: 2 seq(s), root='pattern', 6 frame(s)"` |
| Update applied, playback continued | `"updated: 3 seq(s), root='pattern', 6 frame(s), continued"` |
| Update applied, playback restarted | `"updated: 3 seq(s), root='pattern', 6 frame(s), restarted"` |

### Error

```
{"status":"error","message":"<detail>"}
```

Note: error responses do **not** include a `"led"` field because the LED
index may itself be the source of the error.

---

## Error reference

| Cause | Response message |
|-------|-----------------|
| Malformed JSON | `"JSON parse error: <ArduinoJson error string>"` |
| `"led"` field absent | `"missing required field: 'led' (integer)"` |
| `"led"` out of range | `"'led' value 99 out of range (0-29)"` |
| Unknown `"mode"` value | `"unknown mode 'foo': expected 'replace' or 'update'"` |
| Replace: `"root"` absent | `"mode 'replace' requires field 'root' (string)"` |
| Replace: `"sequences"` absent | `"mode 'replace' requires field 'sequences' (object)"` |
| Replace: `"sequences"` is empty | `"'sequences' object is empty; at least one sequence is required"` |
| Replace: `"root"` names a sequence not present in `"sequences"` | `"LED 0: root sequence 'typo' not found in 'sequences'"` |
| Replace: all steps are sub-sequence refs that resolve to nothing | `"LED 0: playlist is empty after flattening root 'name' (check for missing sub-sequence references)"` |
| Update: no actionable field present | `"update message has no effect: include 'sequences', 'root', and/or 'restart'"` |
| Update: LED has no library yet | `"LED 2 has no sequences yet; use mode 'replace' first"` |
| Update: new `"root"` not in library | `"LED 0 update: root sequence 'missing' not found in library"` |
| Update: root becomes invalid after merge | `"LED 0 update: no valid root sequence set; use 'root' field or send 'replace' first"` |
| Message exceeds buffer | `"message too large (>8192 bytes)"` |

---

## Worked examples

### 1 — Program a single LED, read the response

Send:
```json
{"led":0,"root":"blink","sequences":{"blink":{"steps":[{"rgb":[255,0,0],"hold":500},{"rgb":[0,0,0],"hold":500}]}}}
```

Receive:
```json
{"status":"ok","led":0,"message":"replaced: 1 seq(s), root='blink', 2 frame(s)"}
```

---

### 2 — Missing required field

Send:
```json
{"led":1,"sequences":{"blink":{"steps":[{"rgb":[0,0,255],"hold":300}]}}}
```

Receive:
```json
{"status":"error","message":"mode 'replace' requires field 'root' (string)"}
```

---

### 3 — Root sequence not defined in sequences object

Send:
```json
{"led":2,"root":"main","sequences":{"other":{"steps":[{"rgb":[0,255,0],"hold":400}]}}}
```

Receive:
```json
{"status":"error","message":"LED 2: root sequence 'main' not found in 'sequences'"}
```

---

### 4 — Live color change via update

First, program LED 3:
```json
{"led":3,"root":"pulse","sequences":{"pulse":{"steps":[{"rgb":[0,0,255],"hold":800},{"rgb":[0,0,30],"hold":800}]}}}
```
Receive:
```json
{"status":"ok","led":3,"message":"replaced: 1 seq(s), root='pulse', 2 frame(s)"}
```

Then, change the color without interrupting playback:
```json
{"mode":"update","led":3,"sequences":{"pulse":{"steps":[{"rgb":[255,80,0],"hold":800},{"rgb":[30,8,0],"hold":800}]}}}
```
Receive:
```json
{"status":"ok","led":3,"message":"updated: 1 seq(s), root='pulse', 2 frame(s), continued"}
```

---

### 5 — Update before any replace

Send:
```json
{"mode":"update","led":5,"sequences":{"blink":{"steps":[{"rgb":[255,0,0],"hold":200}]}}}
```

Receive:
```json
{"status":"error","message":"LED 5 has no sequences yet; use mode 'replace' first"}
```

---

### 6 — Malformed JSON

Send:
```
{"led":0,"root":"blink","sequences":{bad json
```

Receive:
```json
{"status":"error","message":"JSON parse error: InvalidInput"}
```

---

## Python client example

```python
import socket, json

HOST = "192.168.1.100"
PORT = 7777

def send_recv(sock, msg):
    """Send a request dict and return the parsed response dict."""
    sock.sendall((json.dumps(msg) + "\n").encode())
    # Read until newline
    buf = b""
    while b"\n" not in buf:
        chunk = sock.recv(1024)
        if not chunk:
            raise ConnectionError("Socket closed before response received")
        buf += chunk
    return json.loads(buf.split(b"\n")[0])

with socket.create_connection((HOST, PORT)) as s:

    # Program LED 0
    resp = send_recv(s, {
        "led": 0,
        "root": "blink",
        "sequences": {
            "blink": {"steps": [
                {"rgb": [255, 0, 0], "hold": 500},
                {"rgb": [0,   0, 0], "hold": 500}
            ]}
        }
    })
    print(resp)  # {'status': 'ok', 'led': 0, 'message': "replaced: 1 seq(s), root='blink', 2 frame(s)"}

    if resp["status"] != "ok":
        print("Error:", resp["message"])
    else:
        import time
        time.sleep(3)

        # Change color mid-sequence
        resp = send_recv(s, {
            "mode": "update",
            "led": 0,
            "sequences": {
                "blink": {"steps": [
                    {"rgb": [0, 255, 0], "hold": 500},
                    {"rgb": [0,   0, 0], "hold": 500}
                ]}
            }
        })
        print(resp)  # {'status': 'ok', 'led': 0, 'message': "updated: ..., continued"}
```

---

## netcat quick test

```bash
# Program LED 0 and print the response
echo '{"led":0,"root":"blink","sequences":{"blink":{"steps":[{"rgb":[255,0,0],"hold":500},{"rgb":[0,0,0],"hold":500}]}}}' \
  | nc 192.168.1.100 7777

# Deliberately trigger an error
echo '{"led":0}' | nc 192.168.1.100 7777
```

---

## Text-format command interface

The controller also accepts a compact plain-text command format on the
same TCP connection. JSON messages and text lines can be freely mixed.
The controller distinguishes them by whether the first non-whitespace
character is `{` (JSON) or a digit (text). Text lines are
newline-terminated.

### Line syntax

```
<led> <increment_ms|"+"> <token> [<token> ...]
```

Each token describes one colour step:

```
[<count>x]<rrggbb>
```

The `count` and `x` prefix are optional. When omitted, `count = 1` is
assumed.

### Fields

| Field | Description |
|---|---|
| `led` | LED index, 0-based integer |
| `increment_ms` | Duration of one time unit in milliseconds, must be ≥ 1. Use `+` to append to the existing sequence (see below). |
| `count` | Number of time units to hold this colour. `0` = freeze forever. Omitting `count` and `x` assumes `count = 1`. |
| `rrggbb` | 6-digit hex RGB colour, case-insensitive |

### Modes

**Replace** (`increment_ms` is a number):
Clears the LED's sequence and starts fresh. The `increment_ms` value is
saved for future `+` append lines on this LED.

**Append** (`increment_ms` is `+`):
Appends the new colour steps to the end of the existing sequence using
the saved `increment_ms`. Playback continues from the current position.
If no replace has been sent yet for this LED, behaves as a replace with
`increment_ms = 100`.

### Special count values

| count | Effect |
|---|---|
| `> 0` | Hold for `count × increment_ms` ms, then advance |
| `= 0` | Freeze on this colour forever; remaining tokens on the line are ignored |
| omitted | Treated as `1` |

### Text response messages

| Situation | Example response message |
|---|---|
| Replace applied | `"text replace: 2 step(s), inc=50ms, 2 frame(s)"` |
| Append applied | `"text append: +1 step(s), total 3 step(s), 3 frame(s)"` |

Errors use the same `{"status":"error","message":"..."}` format as JSON errors.

### Text error reference

| Cause | Response message |
|---|---|
| Fewer than 3 tokens | `"text format: expected '<led> <increment_ms\|+> <count>x<rrggbb> [...]'"` |
| LED index out of range | `"text format: index 99 out of range (0-29)"` |
| `increment_ms` is 0 or negative | `"text format: increment_ms must be >= 1 (use count=0 on a step to freeze forever)"` |
| count is negative | `"text format: count in '...' must be >= 0"` |
| hex colour is not 6 digits | `"text format: invalid token '...' (expected <count>x<6-digit-hex> or bare <6-digit-hex>)"` |
| No valid steps parsed | `"text format: no valid steps parsed"` |

### Text examples

```
0 50 4xff0000 2x000000      LED 0: red 200 ms, off 100 ms, loops
0 50 ff0000 000000          Same — bare hex tokens, count=1 assumed for each
1 100 0xff8800              LED 1: freeze on amber immediately
2 100 3xffa500 0x000000     LED 2: amber 300 ms, then freeze off forever
3 200 ff0000 00ff00 0000ff  LED 3: red, green, blue each 200 ms, loops
```

Append example — building a sequence in stages:

```
0 50 4xff0000 2x000000      Replace: red/off blink
0 + 4x00ff00 2x000000       Append: green/off blink after red
0 + 4x0000ff 2x000000       Append: blue/off blink after green
```

Result: LED 0 cycles red → off → green → off → blue → off → loop.

### Sending text commands with netcat

```bash
echo "0 50 4xff0000 2x000000" | nc 192.168.1.100 7777
```

Response:
```json
{"status":"ok","led":0,"message":"text replace: 2 step(s), inc=50ms, 2 frame(s)"}
```

### Python text sender example

```python
import socket, json

HOST = "192.168.1.100"
PORT = 7777

def send_text(sock, line):
    """Send a text-format command and return the parsed response."""
    sock.sendall((line.strip() + "\n").encode())
    buf = b""
    while b"\n" not in buf:
        chunk = sock.recv(1024)
        if not chunk:
            raise ConnectionError("Connection closed")
        buf += chunk
    return json.loads(buf.split(b"\n")[0])

with socket.create_connection((HOST, PORT)) as s:
    # Replace: red/off blink on LED 0
    print(send_text(s, "0 50 4xff0000 2x000000"))

    # Append: green phase
    print(send_text(s, "0 + 4x00ff00 2x000000"))

    # Mix with JSON on the same connection
    import json as _json
    s.sendall((_json.dumps({
        "led": 1, "root": "pulse",
        "sequences": {"pulse": {"steps": [
            {"rgb": [0, 0, 255], "hold": 800},
            {"rgb": [0, 0,  30], "hold": 800}
        ]}}
    }) + "\n").encode())
    buf = b""
    while b"\n" not in buf:
        buf += s.recv(1024)
    print(_json.loads(buf.split(b"\n")[0]))
```
