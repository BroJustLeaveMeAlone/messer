function make(d) { return d > 0 ? { l: make(d - 1), r: make(d - 1) } : { l: null, r: null }; }
function check(n) { return n.l ? 1 + check(n.l) + check(n.r) : 1; }
const mx = 16;
let total = check(make(mx + 1));
const ll = make(mx);
for (let d = 4; d <= mx; d += 2) { const iters = 1 << (mx - d + 4); let s = 0; for (let i = 0; i < iters; i++) s += check(make(d)); total += s; }
console.log(total + check(ll));