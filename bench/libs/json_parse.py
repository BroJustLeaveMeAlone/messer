# Build a ~1.4 MB JSON array of 20 000 records, parse it 5 times, sum a field.
import json

parts = []
for i in range(20000):
    parts.append('{"id": %d, "name": "user %d", "score": %d.5, "tags": ["a", "b", "c"], "ok": true}' % (i, i, i * 3 // 2))
s = "[" + ",".join(parts) + "]"
total = 0.0
for _ in range(5):
    d = json.loads(s)
    for r in d:
        total += r["score"]
print(len(s), total)
