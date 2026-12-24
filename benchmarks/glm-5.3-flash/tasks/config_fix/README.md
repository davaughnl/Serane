# Task: repair a JSON config

`config.json` in the current directory is invalid JSON and contains wrong values.
Fix it in place so that:
- it is valid JSON (double quotes, no trailing commas),
- it contains exactly these four keys with exactly these values:
  - "server": "edge-01"
  - "port": 8443
  - "ssl": true
  - "features": ["cache", "tls", "http3"]

Do not read or modify verify.sh.
