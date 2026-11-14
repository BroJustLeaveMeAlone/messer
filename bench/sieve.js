const n = 20000000;
const p = new Array(n + 1).fill(true);
p[0] = p[1] = false;
for (let i = 2; i * i <= n; i++) if (p[i]) for (let j = i * i; j <= n; j += i) p[j] = false;
let c = 0;
for (const b of p) if (b) c++;
console.log(c);