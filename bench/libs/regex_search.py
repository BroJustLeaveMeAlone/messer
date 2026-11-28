# Find 100 000 email addresses in a 3.8 MB text.
import re

big = "".join("user%d@mail%d.com, some words here; " % (i, i % 7) for i in range(100000))
print(len(re.findall(r"[\w.]+@\w+\.com", big)))
