# Build a ~2.5 MB CSV of 50 000 rows (some quoted fields), parse it 5 times.
import csv
import io

parts = ["id,name,note,score\n"]
for i in range(50000):
    parts.append('%d,user %d,"says ""hi"", %d",%d\n' % (i, i, i % 7, i % 100))
s = "".join(parts)
total = 0
cells = 0
for _ in range(5):
    rows = list(csv.reader(io.StringIO(s, newline="")))
    for r in rows[1:]:
        cells += len(r)
        total += len(r[2])
print(len(s), cells, total)
