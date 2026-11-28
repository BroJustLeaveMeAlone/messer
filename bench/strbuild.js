let s = "";
for (let i = 0; i < 1000000; i++) { s += String(i * 7); s += ","; }
const parts = s.split(",");
let total = 0;
for (const p of parts) total += p.length;
console.log(s.length, parts.length, total);