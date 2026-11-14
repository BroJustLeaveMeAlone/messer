let seed = 7;
const xs = new Float64Array(3000000);
for (let i = 0; i < xs.length; i++) { seed = seed * 48271 % 2147483647; xs[i] = seed; }
xs.sort();
const n = xs.length;
console.log(xs[0], xs[Math.floor(n / 2)], xs[n - 1]);