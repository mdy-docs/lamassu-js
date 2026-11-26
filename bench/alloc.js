// Making and dropping small objects and arrays: what a script that builds
// points, pairs, records and lists spends its time on. Nearly all of it is
// allocation and the collector's sweep, not the interpreter — an object with
// two properties is two blocks (the object and its entries; three before
// small maps lost their hash index), an array of two is two — so this is the
// benchmark that moves when the allocator or the layout of an object does,
// and the others here should not. Each case keeps only its latest value, so
// everything else is garbage for the next collection; the last one holds
// 100,000 objects live while it churns, which is what a collection costs
// when most of the heap survives it.
import { run } from "./_util.js";

function Point(x, y) {
  this.x = x;
  this.y = y;
}

const N = 500000;

run("alloc_empty_object", N, (n) => {
  let o;
  for (let i = 0; i < n; i++) o = {};
  return o;
});

run("alloc_object_xy", N, (n) => {
  let o;
  for (let i = 0; i < n; i++) o = { x: i, y: i };
  return o;
});

run("alloc_object_9_keys", N, (n) => {
  let o;
  for (let i = 0; i < n; i++) o = { a: i, b: i, c: i, d: i, e: i, f: i, g: i, h: i, j: i };
  return o;
});

run("alloc_new_point", N, (n) => {
  let o;
  for (let i = 0; i < n; i++) o = new Point(i, i);
  return o;
});

run("alloc_array_3", N, (n) => {
  let a;
  for (let i = 0; i < n; i++) a = [i, i, i];
  return a;
});

run("alloc_array_push_3", N, (n) => {
  let a;
  for (let i = 0; i < n; i++) {
    a = [];
    a.push(i);
    a.push(i);
    a.push(i);
  }
  return a;
});

run("alloc_closure", N, (n) => {
  let f;
  for (let i = 0; i < n; i++) f = () => i;
  return f;
});

run("alloc_nested", N, (n) => {
  let o;
  for (let i = 0; i < n; i++) o = { p: [i, i], q: { x: i } };
  return o;
});

run("alloc_array_map", N, (n) => {
  let a;
  const inc = (v) => v + 1;
  for (let i = 0; i < n; i++) a = [i, i, i].map(inc);
  return a;
});

const kept = [];
for (let i = 0; i < 100000; i++) kept.push({ x: i, y: i });

run("alloc_object_xy_100k_live", N, (n) => {
  let o;
  for (let i = 0; i < n; i++) o = { x: i, y: i };
  return kept.length + o.x;
});
