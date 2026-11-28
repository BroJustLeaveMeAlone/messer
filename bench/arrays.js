const n = 10000;
const xs = new Float64Array(n), ys = new Float64Array(n);
const a = new Array(n), b = new Array(n), c = new Array(n).fill(0);
for (let i = 0; i < n; i++) { xs[i] = (i % 100) * 0.5; ys[i] = i % 7; a[i] = i % 1000; b[i] = (i * 7) % 1000; }
for (let r = 0; r < 10000; r++) {
  for (let i = 0; i < n; i++) ys[i] = 0.5 * xs[i] + ys[i] * 0.25;
  for (let i = 0; i < n; i++) c[i] = a[i] + b[i] * 3;
}
let isum = 0, fsum = 0;
for (let i = 0; i < n; i++) { isum += c[i]; fsum += ys[i]; }
console.log(isum, fsum.toFixed(3));