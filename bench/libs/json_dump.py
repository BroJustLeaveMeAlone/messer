# Build 20 000 records as JSON values, then write them out 5 times.
import json

arr = []
for i in range(20000):
    arr.append({"id": i, "name": "user %d" % i, "note": "says \"hi\"\ttwice", "score": i * 1.5 + 0.25,
                "tags": ["a", "b", "c"], "ok": i % 2 == 0})
total = 0
for _ in range(5):
    total += len(json.dumps(arr, separators=(",", ":"), ensure_ascii=False))
print(total)
