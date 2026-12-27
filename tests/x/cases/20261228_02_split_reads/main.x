import allocator as ac
type s_t = struct {
 int a
 i32 b
 u8 c
 u16 d
 f32 e
 f64 f
 [int; 4] t
}
type w_t = struct {
 vec<int> v
 vec<int> g
 vec<u8> u
 vec<s_t> s
 vec<u16> h
 int k
 s_t one
}
fn mix(int h, int x):int {
 return (h ^ x) * 1099511628211 + (h >> 29)
}
fn f1(ptr<w_t> w, vec<int> v, ptr<vec<s_t>> s, vec<u8> u, int a, int b):int {
 int h = a * 31 + b
 return h
}
fn f2(ptr<w_t> w, vec<int> v, ptr<vec<s_t>> s, vec<u8> u, int a, int b):int {
 int h = a * 31 + b
   var c49 = w.one
   for int k50 = 0; k50 < w.u.len(); k50 += 1 {
    int k51 = (w.h[0] as int)
    (*s)[(k51 & 7)] = c49
    c49.a = k50
    for int k54 = 0; k54 < s.len(); k54 += 1 {
     h = mix(h, f1(w, w.v, &w.s, w.u, (a / (((w.k) & 15) + 1)), (w.u[k54] as int)))
     w.g[k50] -= w.s.len()
    }
   }
 return h
}
fn main() {
  var one = s_t{a: 1, b: 2, c: 3, d: 4, e: 5, f: 6, t: [1, 2, 3, 4]}
  var o = w_t{
   g: vec<int>.alloc(&ac.heap, 0, 8),
   u: vec<u8>.alloc(&ac.heap, 0, 8),
   s: vec<s_t>.alloc(&ac.heap, one, 8),
   h: vec<u16>.alloc(&ac.heap, 0, 8),
  }
  var w = &o
  println(f2(w, w.v, &w.s, w.u, 14, 9))
}
