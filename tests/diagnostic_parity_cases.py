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
TAKE = "struct Item{value:i32;} fn take(v:own Item){} "

CASES = {
    "binding": Example("E0100", "resolution.unknown-binding",
                       "fn main(){let x=missing;}", ("missing", "1")),
    "function": Example("E0100", "resolution.unknown-function",
                        "fn main(){missing();}", ("fn main", "fn missing(){} fn main")),
    "constant": Example("E0100", "resolution.unknown-constant",
                        "fn f(v:u8[Count]){} fn main(){}", ("Count", "4")),
    "variant": Example("E0102", "result.constructor",
                       "enum A{tag} enum B{tag} fn f():A fails B{ /* 😀 */ return.tag;} fn main(){}",
                       ("return.tag;", "return ok(.tag);")),
    "conversion": Example("E0102", "type.mismatch",
                          "fn f(x:i64):i32{return(x);} fn main(){}", ("return(x);", "return(x) as i32;")),
    "borrow": Example("E0102", "type.mismatch",
                      "fn read(v:&i32){} fn f(){let a=2;read(a);} fn main(){}", ("read(a);", "read(&a);")),
    "move-later": Example("E0205", "move.consuming-argument",
                          TAKE + "fn f(x:own Item){take(x);take(move x);} fn main(){}", ("take(x);", "")),
    "move-loan": Example("E0205", "move.consuming-argument",
                         TAKE + "fn f(x:own Item){let r=&x;take(x);discard r;} fn main(){}",
                         ("take(x);discard r;", "discard r;take(move x);")),
    "move-loop": Example("E0205", "move.consuming-argument",
                         TAKE + "fn f(x:own Item){while(true){take(x);}} fn main(){}",
                         ("while(true){take(x);}", "take(move x);")),
    "move-import": Example("E0205", "move.consuming-argument",
                           "import lib; struct Pair{a:own lib::Item;} "
                           "fn f(p:Pair){lib::take(1,p.a);lib::take(2,move p.a);} fn main(){}",
                           ("lib::take(1,p.a);", ""),
                           library="pub struct Item{pub value:i32;} pub fn take(n:i32,v:own Item){}"),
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


def limit(rule, body, before, after):
    return Example("E0902", "borrow." + rule, body + " fn main(){}", (before, after), kind="conservative")


ITEM = "struct Item{value:i32;} "
SHARED = "ref struct S<ref T:Copy>{x:T;} "
SLICE = "ref struct It{rest:SliceMut<u32>;} "
RESTORE = (SLICE + "fn take(a:SliceMut<u32>,b:SliceMut<u32>):SliceMut<u32> from a{return move a;}"
           "fn f(p:&mut It){p.rest=take(move p.rest,move p.rest);} fn main(){}")

CASES.update({
    "nested-parameter": limit("nested-parameter", VIEW + "fn f(v:&V?){}", "v:&V?", "v:&V"),
    "nested-result": limit("nested-result", VIEW + "fn f(v:&V):(&V)?{return v;}", "(&V)?", "&V"),
    "mutable-carrier": limit("mutable-carrier", "ref struct M{m:&mut i32;} fn f(m:&M):&M{return m;}",
                             "m:&mut i32", "m:&i32"),
    "closure-reference": limit("closure-reference",
                               VIEW + "fn apply<F:Fn(&V):&V>(f:F){} fn f(){apply(fn(p:&V)=>p);}",
                               "Fn(&V):&V>(f:F){} fn f(){apply(fn(p:&V)=>p)",
                               "Fn(&V):i32>(f:F){} fn f(){apply(fn(p:&V)=>*p.p)"),
    "generic-carrier": limit("generic-carrier",
                             SHARED + "interface Iter{ref type Item:Copy;} "
                             "fn keep<I:Iter>(s:&S<I.Item>):&S<I.Item>{return s;}",
                             "ref type Item", "type Item"),
    "carrier-argument": limit("carrier-argument",
                              SHARED + "ref struct M{m:&mut i32;} fn keep<ref T:Copy>(s:&S<T>):&S<T>{return s;}"
                              "fn f(){var a=42;let m=M{m:&mut a};let s=S<&M>{x:&m};let t=keep(&s);}",
                              "let m=M{m:&mut a};let s=S<&M>{x:&m};", "let s=S<&i32>{x:&a};"),
    "store-plan": limit("indirect-store-plan",
                        "ref struct Box<ref T>{v:T?;} fn Box.set(self:&mut Self,v:T){self.v=move v;}"
                        "fn f(){let s=Box<&u32>.set;}", "let s=Box<&u32>.set;",
                        "let a:u32=1;var b=Box<&u32>{v:null};b.set(&a);"),
    "pointer-anchor": limit("pointer-anchor",
                            "fn q(x:u32*):u32*{return x;} fn f(x:u32*){unsafe{let s=Slice.from_raw_parts(q(x).add(1),1);}}",
                            "let s=Slice.from_raw_parts(q(x).add(1),1);", "let p=q(x).add(1);let s=Slice.from_raw_parts(p,1);"),
    "temporary-loan": limit("temporary-loan", ITEM + "fn f(){let r=&(new Item{value:1}).value;let x=*r;}",
                            "let r=&(new Item{value:1}).value;", "let owner=new Item{value:1};let r=&owner.value;"),
    "deferred-loan": limit("deferred-loan",
                           ITEM + "fn inspect(p:&i32){} fn f(){defer inspect(&(new Item{value:1}).value);}",
                           "defer inspect(&(new Item{value:1}).value);",
                           "let owner=new Item{value:1};defer inspect(&owner.value);"),
    "temporary-field": limit("temporary-field",
                             ITEM + "struct Wrap{item:own Item;} fn f(){let item=(Wrap{item:new Item{value:1}}).item;}",
                             "let item=(Wrap{item:new Item{value:1}}).item;",
                             "let w=Wrap{item:new Item{value:1}};let item=move w.item;"),
    "deferred-result": limit("deferred-result",
                             "enum E{bad,} fn set(out:&mut Result<i32,E>){*out=ok(1);}"
                             "fn f(){var r:Result<i32,E>=ok(1);discard r;defer set(&mut r);}",
                             "defer set(&mut r);", "set(&mut r);discard r;"),
    "result-owner": limit("result-owner",
                          "enum E{bad,} fn f(c:bool):i32{let a:Result<i32,E>=ok(1);let b:Result<i32,E>=ok(2);"
                          "var q=&a;if(c){q=&b;}return match *q{ok(n)=>n,err(_)=>0,};}",
                          "var q=&a;if(c){q=&b;}", "let q=&a;discard b;"),
    "indirect-move": limit("indirect-move", SLICE + "fn f(p:&mut It){let q=&mut *p;let v=move q.rest;}",
                           "let q=&mut *p;let v=move q.rest;", "let v=move p.rest;p.rest=move v;"),
    "returned-origin": limit("returned-origin",
                             "fn id(x:&i32):&i32{return x;} fn f(c:bool){var x=1;var r=&x;while(c){r=id(r);}}",
                             "r=id(r);", "r=id(&x);"),
    # Only the source of the record changes. Keep the operation that needs
    # the inner loan so the corrected program still exercises the read.
    "carried-origin": limit("carried-origin",
                            VIEW + "fn get(r:&V):&i32 from r.p{return r.p;}"
                            "fn f(v:V*){unsafe{let r=&*v;let p=get(r);}}",
                            "fn f(v:V*){unsafe{let r=&*v;", "fn f(v:&V){{let r=v;"),
    "liveness": limit("reference-liveness",
                      VIEW + "fn f(v:V*){unsafe{let r=&*v;let p=r.p;let x=*p;}}",
                      "fn f(v:V*){unsafe{let r=&*v;", "fn f(v:&V){{let r=v;"),
    "dereference": limit("dereference-origin", VIEW + "fn f(v:V*){unsafe{let r=&*v;let x=*r.p;}}",
                         "fn f(v:V*){unsafe{let r=&*v;", "fn f(v:&V){{let r=v;"),
    "indirect-field": limit("indirect-field", VIEW + "fn f(v:&V*){unsafe{let r=&**v;let p=r.p;}}",
                            "fn f(v:&V*){unsafe{let r=&**v;", "fn f(v:&V){{let r=v;"),
})

# Anchor both the failed expression and the specific origin independently of
# command agreement. Several examples differ only in how the loan is used.
LIMIT_EVIDENCE = {
    "nested-parameter": ("v", "declaration", "v"),
    "nested-result": ("fn f(v:&V):(&V)?{return v;}", "contract", "fn f(v:&V):(&V)?"),
    "mutable-carrier": ("fn f(m:&M):&M{return m;}", "contract", "fn f(m:&M):&M"),
    "closure-reference": ("fn(p:&V)=>p", "contract", "fn(p:&V)"),
    "generic-carrier": ("fn keep<I:Iter>(s:&S<I.Item>):&S<I.Item>{return s;}",
                        "contract", "fn keep<I:Iter>(s:&S<I.Item>):&S<I.Item>"),
    "carrier-argument": ("keep(&s)", "expression", "keep(&s)"),
    "store-plan": ("Box<&u32>.set", "contract", "fn Box.set(self:&mut Self,v:T)"),
    "pointer-anchor": ("q(x).add(1)", "expression", "q(x).add(1)"),
    "temporary-loan": ("let r=&(new Item{value:1}).value;", "loan", "&(new Item{value:1}).value"),
    "deferred-loan": ("&(new Item{value:1}).value", "loan", "&(new Item{value:1}).value"),
    "temporary-field": ("(Wrap{item:new Item{value:1}}).item", "expression", "(Wrap{item:new Item{value:1}})"),
    "deferred-result": ("set(&mut r)", "expression", "&mut r"),
    "result-owner": ("*q", "expression", "*q"),
    "indirect-move": ("move q.rest", "expression", "q.rest"),
    "returned-origin": ("id(r)", "loan", "id(r)"),
    "carried-origin": ("get(r)", "loan", "&*v"),
    "liveness": ("p", "expression", "p"),
    "dereference": ("*r.p", "expression", "r.p"),
    "indirect-field": ("r.p", "expression", "r.p"),
}
