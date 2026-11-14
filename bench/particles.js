const n = 10000;
const ps = [];
for (let i = 0; i < n; i++) ps.push({ x: i % 100, y: i % 37, vx: (i % 7) * 0.1, vy: (i % 11) * 0.1, mass: 1.0 + i % 3, alive: true });
for (let s = 0; s < 10000; s++)
  for (let i = 0; i < n; i++) { const p = ps[i]; p.vy -= 0.01; p.x += p.vx * 0.01; p.y += p.vy * 0.01; }
let cx = 0, cy = 0, m = 0;
for (const p of ps) { cx += p.x * p.mass; cy += p.y * p.mass; m += p.mass; }
console.log((cx / m).toFixed(3), (cy / m).toFixed(3));