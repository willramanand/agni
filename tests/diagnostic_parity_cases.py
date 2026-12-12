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
