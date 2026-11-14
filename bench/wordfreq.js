const vocab = [];
for (let k = 0; k < 2000; k++) vocab.push("w" + (k * 7919 % 10007) + "x");
let seed = 42;
const counts = new Map();
for (let i = 0; i < 3000000; i++) { seed = seed * 48271 % 2147483647; const w = vocab[seed % 2000]; counts.set(w, (counts.get(w) || 0) + 1); }
let best = 0;
for (const v of counts.values()) best = Math.max(best, v);
console.log(counts.size, best);