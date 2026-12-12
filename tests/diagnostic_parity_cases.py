"""Additional examples for the diagnostic parity matrix, with nearby accepted programs."""
from dataclasses import dataclass


@dataclass(frozen=True)
class Example:
    code: str
    rule: str
    body: str
    change: tuple[str, str]
    kind: str = "proven"
    library: str = ""

    def control(self):
        before, after = self.change
        assert self.body.count(before) == 1, self
        return self.body.replace(before, after)


VIEW = "ref struct V{p:&i32;} "
LINEAR = "linear struct Txn{id:i32;} "
HOLDER = LINEAR + "struct H{t:Txn;n:i32;} fn mk():H{return H{t:Txn{id:1},n:2};} "
MARKER = "struct A<T>{p:T*?;}\n/// Invariant.\n"

CASES = {
    "binding": Example("E0100", "resolution.unknown-binding",
                       "fn main(){let x=missing;}", ("missing", "1")),
    "function": Example("E0100", "resolution.unknown-function",
                        "fn main(){missing();}", ("fn main", "fn missing(){} fn main")),
    "constant": Example("E0100", "resolution.unknown-constant",
                        "fn f(v:u8[Count]){} fn main(){}", ("Count", "4")),
    "view-box": Example("E0207", "storage.boxed-ref-struct",
                        VIEW + "fn main(){let n=1;let x=new V{p:&n};}", ("new V", "V")),
    "view-owner": Example("E0207", "storage.owned-ref-struct",
                          VIEW + "fn f(o:own V){} fn main(){}", ("own V", "V")),
    "view-enum": Example("E0207", "storage.ref-payload",
                         VIEW + "enum E{A{v:V}} fn main(){}", ("enum E", "ref enum E")),
    "view-field": Example("E0207", "storage.ref-struct-reference",
                          VIEW + "ref struct S{v:&V;} fn main(){}", ("v:&V", "v:V")),
    "view-global": Example("E0207", "storage.global-ref-struct",
                           VIEW + "const k:i32=1;const g:V=V{p:&k}; fn main(){}", ("g:V=V{p:&k}", "g:i32=k")),
    "view-static": Example("E0207", "storage.static-ref-struct",
                           VIEW + "const k:i32=1;static g:V=V{p:&k}; fn main(){}", ("g:V=V{p:&k}", "g:i32=1")),
    "foreign": Example("E0208", "linear.foreign-destructure",
                       "import lib; import lib::Txn; fn lose(t:Txn){let Txn{id}=move t;} fn main(){}",
                       ("let Txn{id}=move t;", "lib::end(move t);"),
                       library="pub linear struct Txn{pub id:i32;} pub fn end(t:Txn){let Txn{id}=move t;}"),
    "pattern": Example("E0208", "linear.pattern", HOLDER + "fn main(){let H{n,..}=mk();}",
                       ("H{n,..}=mk();", "H{n,t}=mk();let Txn{id}=move t;")),
    "projection": Example("E0208", "linear.projection", HOLDER + "fn main(){let n=mk().n;}",
                          ("n=mk().n;", "H{n,t}=mk();let Txn{id}=move t;")),
    "allocation": Example("E0208", "linear.storage", LINEAR + "fn main(){let p=new Txn{id:1};}",
                          ("let p=new", "let Txn{id}=")),
    "unused": Example("E0208", "linear.unused", LINEAR + "fn main(){discard Txn{id:1};}",
                      ("discard", "let Txn{id}=")),
    "statement": Example("E0301", "result.unhandled-statement",
                         "enum E{bad} fn work():i32 fails E{return ok(1);} "
                         "fn run():i32 fails E{work();return ok(0);} fn main(){}", ("work();", "try work();")),
    "non-result": Example("E0302", "try.non-result",
                          "enum E{bad} fn f():i32 fails E{let v=try 1;return ok(v);} fn main(){}",
                          ("try 1", "1")),
    "alloc-error": Example("E0302", "try.missing-alloc-error",
                           "enum E{bad} struct P{v:i32;} fn f():i32 fails E{let p=try new P{v:1};return ok(p.v);}"
                           " fn main(){}", ("try new", "new")),
    "c-access": Example("E0601", "unsafe.c-storage-access",
                        "extern C let flag:i32; fn f():i32{return flag;} fn main(){}",
                        ("return flag;", "unsafe{return flag;}")),
    "c-borrow": Example("E0601", "unsafe.c-storage-borrow",
                        "extern C let flag:i32; fn f(){discard &flag;} fn main(){}",
                        ("discard &flag;", "unsafe{discard &raw flag;}")),
    "unsafe": Example("E0830", "unsafe.missing-block",
                      "unsafe fn danger(){} fn f(){danger();} fn main(){}", ("danger();", "unsafe{danger();}")),
    "condition": Example("E0863", "marker.invalid-condition",
                         MARKER + "A<T:Copy> impl unsafe Share; fn main(){}", ("T:Copy", "T:Share")),
    "concrete": Example("E0863", "marker.concrete-arguments",
                        MARKER + "A<u8*> impl unsafe Share; fn main(){}", ("<u8*>", "<T>")),
    "parameter": Example("E0863", "marker.parameter-name",
                         MARKER + "A<i32> impl unsafe Share; fn main(){}", ("<i32>", "<T>")),
}


# E0204. A nearby accepted change is a test control, never an automatic edit.
FIELD = "ref struct V{p:&i32;n:i32;} fn f(v:&V):&i32 from "
ITER = ("interface Iter{ref type Item;fn next(self:&mut Self):Self.Item?;} "
        "ref struct Items impl Iter{s:Slice<u32>;at:usize;} type Items.Item=&u32; "
        "fn Items.next(self:&mut Items):&u32? from self{if(self.at>=self.s.len()){return null;}"
        "self.at+=1;return &self.s[self.at-1];} fn main(){}")
PUT = "fn put<ref T>(d:&mut T,v:T){} "
THREAD = "import std::thread; "

CASES.update({
    "source": Example("E0204", "borrow.source-without-borrow",
                      "fn f(a:&i32):i32 from a{return *a;} fn main(){}", (" from a", "")),
    "missing-input": Example("E0204", "borrow.missing-input",
                             "fn f():&mut i32{var n=1;return &mut n;} fn main(){}",
                             ("f():&mut i32{var n=1;return &mut n;", "f(n:&mut i32):&mut i32{return n;")),
    "invalid-input": Example("E0204", "borrow.invalid-input",
                             "fn f(a:&i32,b:i32):&i32 from b{return a;} fn main(){}", ("from b", "from a")),
    "duplicate-input": Example("E0204", "borrow.duplicate-input",
                               "fn f(a:&i32):&i32 from a,a{return a;} fn main(){}", ("from a,a", "from a")),
    "exclusive-input": Example("E0204", "borrow.exclusive-input",
                               "fn f(a:&i32):&mut i32 from a{return a;} fn main(){}", ("&mut i32", "&i32")),
    "invalid-field": Example("E0204", "borrow.invalid-field",
                             FIELD + "v.x{return v.p;} fn main(){}", ("from v.x", "from v.p")),
    "unborrowed-field": Example("E0204", "borrow.unborrowed-field",
                                FIELD + "v.n{return v.p;} fn main(){}", ("from v.n", "from v.p")),
    "borrow-field": Example("E0204", "storage.borrowed-field", "struct S{p:&i32;} fn main(){}",
                            ("struct S", "ref struct S")),
    "borrow-payload": Example("E0204", "storage.borrowed-payload", "enum E{A{v:&i32}} fn main(){}",
                              ("enum E", "ref enum E")),
    "borrow-global": Example("E0204", "storage.global-borrow",
                             "const k:i32=1;const g:&i32=&k; fn main(){}", ("g:&i32=&k", "g:i32=k")),
    "borrow-static": Example("E0204", "storage.static-borrow",
                             "const k:i32=1;static g:&i32=&k; fn main(){}", ("g:&i32=&k", "g:i32=1")),
    "borrow-owner": Example("E0204", "storage.owned-borrow",
                            "fn f(o:own &i32){} fn main(){}", ("own &i32", "&i32")),
    "closure-result": Example("E0204", "borrow.closure-result",
                              "fn main(){let g=fn(x:&i32)=>x;}", ("=>x", "=>*x")),
    "closure-escape": Example("E0204", "borrow.escaping-closure",
                              "fn f<F:Fn():i32>(v:F):F{return move v;} fn main(){}",
                              (":F{return move v;", ":i32{return v();")),
    "nested": Example("E0204", "borrow.nested-closure",
                      "fn f<F:Fn():i32>(v:F?){} fn main(){}", ("v:F?", "v:F")),
    "transfer": Example("E0204", "borrow.transfer-capture",
                        "fn f<F:Fn():i32+Transfer>(v:F){} fn main(){let x=1;f(fn():i32=>x);}",
                        ("fn():i32", "fn [move x]():i32")),
    "associated": Example("E0204", "borrow.associated-type",
                          "interface Iter{type Item;} struct S impl Iter{} type S.Item=&u32; fn main(){}",
                          ("type Item", "ref type Item")),
    "lending-impl": Example("E0204", "borrow.lending-implementation", ITER, ("from self", "from self.s")),
    "lending-requirement": Example("E0204", "borrow.lending-requirement",
                                   "interface Get{ref type Item;fn get(self:&mut Self,key:&u32):Self.Item from key;}"
                                   " fn main(){}", ("from key", "from self")),
    "scope": Example("E0204", "borrow.scope-escape",
                     THREAD + "fn main(){thread::scope(fn(s:&thread::Scope){let x:u64=5;"
                     "let a=s.start(fn():u64{return x;});(move a).join();});}",
                     ("start(fn()", "start(fn [move x]()")),
    "scoped-input": Example("E0204", "borrow.scoped-input",
                            THREAD + "fn go(s:&thread::Scope,v:&u64):u64{let a=s.start(fn():u64{return *v;});"
                            "return (move a).join();} fn main(){}",
                            ("let a=s.start(fn():u64{return *v;", "let x=*v;let a=s.start(fn [move x]():u64{return x;")),
    "store-argument": Example("E0204", "borrow.store-argument",
                              "fn put<ref T>(d:&mut T,v:T?){} fn main(){let a=1;var r=&a;let b=2;put(&mut r,&b);}",
                              ("v:T?", "v:T"), kind="conservative"),
    "same-loan-call": Example("E0204", "borrow.same-loan-call",
                              PUT + "fn main(){let a=1;var r=&a;let m=&mut r;let b=2;put(m,&b);}",
                              ("let m=&mut r;let b=2;put(m,", "let b=2;put(&mut r,")),
    "same-loan-store": Example("E0204", "borrow.same-loan-store",
                               "fn f(d:&mut &i32,v:&i32){*d=v;} fn main(){}",
                               ("*d=v;", "let copy=*d;discard copy;")),
    "indexed-store": Example("E0204", "borrow.indexed-store",
                             "fn change(d:&mut (&i32)[2],v:&i32){d[0]=v;} fn main(){}",
                             ("d[0]=v;", "let r=d[0];discard r;")),
    "indirect-store": Example("E0204", "borrow.indirect-store",
                              "import std::memory::arena::Arena; import std::memory::arena::ArenaList; "
                              "import std::memory::AllocRef; fn main(){let arena=Arena.new(AllocRef.heap());"
                              "var l=ArenaList<&u32>.new(&arena);let b:u32=2;let m=&mut l;m.push(&b);}",
                              ("let m=&mut l;m.push", "l.push")),
    "arm": Example("E0204", "borrow.arm-escape",
                   "fn f(a:&i32):&i32{return if true {let n=1;&n}else{a};} fn main(){}",
                   ("let n=1;&n", "let n=1;a")),
    "nonstatic": Example("E0204", "borrow.nonstatic-result",
                         "fn f():&i32{let n=1;return &n;} fn main(){}",
                         ("f():&i32{let n=1;return &n;", "f(n:&i32):&i32{return n;")),
    "temporary": Example("E0204", "borrow.temporary-receiver",
                         "fn main(){let r=&20;discard r;}", ("let r=&20;", "let x=20;let r=&x;")),
    "defer": Example("E0204", "borrow.deferred-temporary",
                     "fn inspect(x:&i32){} fn main(){defer inspect(&20);}",
                     ("defer inspect(&20);", "let x=20;defer inspect(&x);")),
    "split": Example("E0204", "borrow.split-result",
                     "ref struct It{rest:SliceMut<u32>;} fn f(p:&mut It):&mut u32 from p.rest"
                     "{return &mut p.rest[0];} fn main(){}", ("from p.rest", "from p")),
})
