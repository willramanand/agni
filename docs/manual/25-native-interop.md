# Native interop: COM, `BSTR` and binding overlays

Chapter 17 covers plain C: `extern C`, variadics (`E0870` / `E0871`), run-time loading with
`std::dylib` (`E0872`) and `agni bind-c`. This chapter covers what sits on top of it on Windows and
Linux: Windows COM objects (`std::os::windows::com`, `std::os::windows::ole`, `std::os::windows::bstr`), `agni bind-c
--com`, and binding overlays that turn SAL / `vk.xml` annotations into pointer contracts.
The “Objective-C (macOS)” section of `docs/Agni_Language_Spec.md`
describes planned macOS bindings and Blocks. Support requires execution
tests on macOS.

## Mental Model

Native interop layers **ownership, error translation, and contract verification** on top of raw C ABIs:

```text
  Agni safe code   Com<T> (AddRef/Release) ──► Com<T>.get(): &T ──► generated wrapper fn
                     │                              │                       │
                     ▼                              ▼                       ▼
                 drop() = Release()         Sealed vtable struct      unsafe { lpVtbl->Slot(...) }
                 cast<U>() = QueryInterface()                         com::require / Com.adopt_out
```

1. **Sealed COM interfaces + `Com<T>` smart handles:** An interface struct `IFoo` is unforgeable outside its generated binding module: its fields (`lpVtbl`, `com_seal: com::Sealed`) are private and non-`Copy`. Safe code can never construct or move an `IFoo` by value—it only ever borrows `&IFoo` from `Com<T>.get()`, guaranteeing a live `AddRef`-counted object behind every method call.
2. **Thread-bound apartments (`ole::Apartment`) and `Bstr` ownership:** `ole::initialize()` binds the current thread to the COM multithreaded apartment (`CoUninitialize()` on drop), while `Bstr` owns an OLE-allocated length-prefixed UTF-16 string (`SysAllocStringLen` / `SysFreeString` on drop).
3. **Binding overlays bridge what C headers omit:** C headers and SAL/MIDL annotations rarely specify whether a callee `AddRef`s an interface argument, whether a non-negative `HRESULT` other than `S_OK` (such as `DXGI_STATUS_OCCLUDED`) is meaningful, or whether an interface is free-threaded. A strict TOML overlay (`--overlay`) turns those SDK contracts into safe vs `unsafe` wrapper signatures and `Share`/`Transfer` promises.

## Why This Design

1. **Separating `IFoo` (vtable layout) from `Com<IFoo>` (reference count):** In C, an `IFoo*` mixes object identity with manual `AddRef`/`Release` accounting. In Agni, `Com<IFoo>` owns the reference count while `&IFoo` is a zero-cost borrow of the vtable pointer. Moving `Com<IFoo>` transfers ownership without touching atomic refcounts; `.clone()` bumps `AddRef`; `.get()` borrows `&IFoo` cleanly through `from self`.
2. **Thread-safety opt-in via SDK citation (`[[interface]]`):** Guessing that an arbitrary COM interface is thread-safe causes silent race conditions in apartment-threaded components. Keeping `Com<T>` non-`Share` and non-`Transfer` unless an overlay supplies an explicit SDK citation (`E0863` enforces a `///` invariant on `impl unsafe Share`/`Transfer`) guarantees thread safety is audited, never assumed.
3. **Conservative `unsafe fn` when SAL is ambiguous:** C headers routinely annotate uncounted callbacks (`SetPipelineState`) the same way as retained ones (`CreateDecoderFromStream`). Keeping wrappers `unsafe fn` whenever a pointer could outlive the call—and requiring explicit `[[addref]]`, `[[single]]`, or `[[address]]` overlay entries—prevents use-after-free bugs in GPU and COM pipelines.
4. **Separate `Bstr` type instead of overloading `WString`:** A COM `BSTR` is not a plain null-terminated `u16*` array: it lives in the OLE allocator, stores a 32-bit byte-length prefix immediately before the pointer, permits interior `0` units, and treats `null` as `""`. Giving `Bstr` its own type prevents mixing `malloc`/`ArrayList` buffers with `SysFreeString`.

## COM references: `Com<T>`

A COM interface is a sealed struct whose first field is the vtable pointer (`lpVtbl`, private) and
whose second is a `com::Sealed` marker: no code outside its module can build one, and it is not
`Copy`, so the only `&T` safe code ever holds is the one `Com<T>.get()` lends from a live object.
It conforms to `com::Interface` (an `unsafe interface`: `impl unsafe` plus a `/// Invariant:`) by
giving its IID. `Com<T>` owns one reference to an object through interface `T`:
`clone()` is `AddRef`, drop is `Release`, and `cast<U>()` is `QueryInterface`, which fails with the
`HResult` (`E_NOINTERFACE`) and leaks nothing either way.

| Call | COM | Notes |
|---|---|---|
| `Com<T>.from_raw(p)` | adopt | unsafe: `p` must carry one reference |
| `c.into_raw()` / `c.as_raw()` | give back / borrow | no Release / no AddRef |
| `c.get()` | `&T` | reaches the generated wrapper methods |
| `c.clone()` | `AddRef` | another owned reference |
| `c.cast<U>()` | `QueryInterface` | `Com<U> fails HResult` |
| `Com<T>.adopt_out(hr, out)` | out-parameter | fails with `hr < 0`, `E_POINTER` on a null success |

`HResult` is `distinct i32` (negative = failure). A generated wrapper fails with it when the code is
negative and drops success codes, except for methods the overlay marks `status`, which return the
success code (`S_FALSE`, `DXGI_STATUS_OCCLUDED`) as the value. A `status` entry on a base
interface's method also covers that method on every derived interface (`IDXGISwapChain.Present`
marks `IDXGISwapChain3.Present` too). `HResult.message()` is the system
text (`FormatMessageW`). `com::check`, `com::require` and `com::status` are the three helpers the
wrappers use:

```agni run expect-exit=0
module native::hresult;

import std::os::windows::com;

fn first_failure(code: i32): i32 fails com::HResult {
    try com::require(code);
    return ok(0);
}

fn main(): i32 {
    let s = match com::status(com::S_FALSE) { ok(v) => v.code(), err(e) => -1, };
    if (s != 1) {
        return 1;
    }
    match first_failure(com::E_NOINTERFACE) {
        ok(v) => {
            return 2;
        },
        err(e) => {
            if (e.failed() && e.code() == com::E_NOINTERFACE) {
                return 0;
            }
            return 3;
        },
    }
}
```

`Com<T>` is `Share` / `Transfer` exactly when `T` is. Interfaces are neither unless the binding
config grants them with an SDK citation (below), because COM threading is a per-interface promise.

## Apartments and objects: `std::os::windows::ole`

`ole::initialize()` joins the thread to the multithreaded apartment and returns an `Apartment`
whose drop is `CoUninitialize` (it never leaves its thread). `ole::create_instance<U>(&clsid)` is
`CoCreateInstance` for an in-process server, asking for `U`'s IID. Importing `std::os::windows::ole` links
`ole32` by itself; a program that only passes `Com<T>` values around links nothing extra.

```agni ignore
let apartment = try ole::initialize();
let factory = try ole::create_instance<IWICImagingFactory>(&clsid_wic_imaging_factory());
let stream = try factory.get().CreateStream();          // safe: proved wrapper
// Safe: the binding's overlay vouches the decoder AddRefs the stream it keeps ([[addref]]).
let decoder = try factory.get().CreateDecoderFromStream(istream.get(), null, options);
var width: c_uint = 0;
var height: c_uint = 0;
try frame.get().GetSize(&mut width, &mut height);       // `__RPC__out UINT*` -> `&mut c_uint`
```

## Strings: `Bstr`

`std::os::windows::bstr::Bstr` owns one `BSTR`: length-prefixed UTF-16 from `SysAllocStringLen`, freed by
`SysFreeString` on drop. A null `BSTR` is the empty string, and embedded NULs are kept (the length
is the prefix, not the first zero). `units()` borrows the UTF-16 units, `view()` checks them as a
`Utf16View`, `to_string()` converts to UTF-8, lossy (U+FFFD per unpaired surrogate). Importing the
module links `oleaut32`.

```agni
module native::bstr_units;

import std::memory::AllocError;
import std::os::windows::bstr::Bstr;

fn units_with_nul(): usize fails AllocError {
    let units: u16[3] = [104, 0, 105];
    let text = try Bstr::from_units(units[..]);
    return ok(text.units().len()); // 3: the NUL is part of the string
}

fn main(): i32 {
    return 0;
}
```

Ownership across a COM call follows the IDL rule: an `[in] BSTR` is the caller's (the callee only
reads it), an `[out] BSTR*` is allocated by the callee and freed by the caller. Generated wrappers
spell both (next section), so neither side frees twice.

## Binding COM headers with `agni bind-c --com`

`--com` (Windows targets only; other targets are refused and nothing is written) reads the SDK's C
declarations (`CINTERFACE`) and emits, per interface `X`:

- `c struct XVtbl` with every slot in vtable order (inherited ones flattened), `this: X*` non-null;
- the sealed `struct X impl unsafe com::Interface { lpVtbl: const XVtbl*; com_seal: com::Sealed; }`
  and `fn X.iid()` when the headers give the IID (`DEFINE_GUID IID_X` or the `MIDL_INTERFACE("..")`
  text; two different definitions drop it rather than guess);
- one `pub fn X.Method(self: &X, ..)` wrapper per slot except the IUnknown three, `pub unsafe fn`
  when a parameter is not proved (below).

| Slot shape | Wrapper |
|---|---|
| `HRESULT M(.., REFIID, void**)` | `M<U: com::Interface>(..): com::Com<U> fails com::HResult` |
| `HRESULT M(.., Y**)` (Y an interface) | `M(..): com::Com<Y> fails com::HResult` |
| `HRESULT M(.., BSTR*)` / `LPBSTR` | `M(..): bstr::Bstr fails com::HResult` (caller owns it) |
| `BSTR` parameter | `&bstr::Bstr` (borrowed, passed with `as_raw()`) |
| `HRESULT M(..)` marked `status` | `M(..): com::HResult fails com::HResult` |
| other `HRESULT M(..)` | `M(..) fails com::HResult` |
| struct result (`GetDesc`, `GetCPUDescriptorHandleForHeapStart`) | `M(..): R` |

A struct result uses the MSVC member-function form (a hidden result pointer after `this`, even for
8-byte structs), which older SDK declarations spell wrongly as a by-value return.

A wrapper is safe to call when every parameter is proved: a pointer-free value (scalar, enum,
struct of them), a `Bstr` or `Com<Y>` form above, or a pointer whose SAL / MIDL annotation names
its use. `_In_ const T*` / `__RPC__in` is `&T`, the `_opt_` forms are `(&T)?`, `_Out_` / `_Inout_ T*`
/ `__RPC__out` is `&mut T` (T pointer-free), and `_In_ Y*` (Y an interface) is `&Y`. Anything else
(a sized buffer `_In_reads_(n)` / `__RPC__in_ecount_full(n)`, an unannotated pointer, a union, a
character buffer such as `__RPC__in LPCWSTR` or `_Out_ LPWSTR`, whose callee reads or writes past one
element) keeps the raw parameter and makes the wrapper `pub unsafe fn`; so does an overlay
`[[unsafe]]` entry. An interface argument (`&Y` / `(&Y)?`) is a borrow only for the call, but a
callee may keep the pointer without `AddRef` (D3D12 command lists record `SetPipelineState(pso)`,
`CopyResource(dst, src)`, `EndQuery(heap, ..)` uncounted: drop `pso` before the list is done and
the GPU reads freed memory). No header shows which callees do, so a wrapper with an interface
argument stays `pub unsafe fn` (same parameter types) unless an overlay `[[addref]]` entry vouches
that the callee AddRefs what it keeps. The caller of such an `unsafe` call keeps the object alive
as long as the callee may use it:

```agni ignore
// SAFETY: `pso` outlives the command list's execution (fence waited below).
unsafe {
    list.get().SetPipelineState(pso.get());
}
```

SAL does not count elements, so two more rules keep a wrapper unsafe:

- a count-like integer parameter (`NumViews`, `cCount`, `nItems`, `BufferSize`) beside a pointer:
  the pointer may be that many elements (`OMSetRenderTargets`). An overlay `[[single]]` entry
  (`interface`, `method`, `param`) states it is one;
- an address-like value (`D3D12_CPU_DESCRIPTOR_HANDLE`, `D3D12_GPU_VIRTUAL_ADDRESS`: a name with
  `HANDLE` / `ADDRESS`, a struct whose only field is an integer `ptr`, or an overlay `[[address]]`
  `type`), by value, by pointer or inside a struct: the callee writes where it points.

A sized out-array (`_Out_writes_(n) Y**`) keeps its raw parameters, and the `Com<Y>` / `Com<U>` /
`Bstr` result forms are safe only when the slot says it is one out value (`_COM_Outptr_`, `_Out_`,
`__RPC__deref_out_opt`). A slot that
cannot be typed (an unbound record by value) stays a layout-only `void*?` field so later slots keep
their offsets.

## Binding overlays

`--overlay FILE.toml` gives facts the C declarations cannot: pointer contracts, COM `status`
methods, and per-interface thread safety. Contracts also come from SAL annotations in the header
(`_In_reads_(n)`, `_Out_writes_(n)`, `_In_opt_`, `_COM_Outptr_`) and from the Vulkan registry
(`python scripts/vk_overlay.py vk.xml vk.toml` turns `len` / `optional` into an overlay). They land
in the `.bind-c.toml` manifest; a header annotation and an overlay entry that disagree are `E0803`.

```toml
schema = 1

[[param]]
function = "draw"
param = "points"
contract = "reads"
len = "count"

[[interface]]
name = "ID3D12Device"
share = "D3D12 docs: the device is free-threaded"
transfer = "D3D12 docs: the device is free-threaded"

[[status]]  # returns S_OK / DXGI_STATUS_OCCLUDED as the value; also IDXGISwapChain1..4.Present
interface = "IDXGISwapChain"
method = "Present"

[[unsafe]]  # the header's annotations under-state this method's contract
interface = "ID3D12GraphicsCommandList"
method = "Close"

[[addref]]  # the callee AddRefs any interface argument it keeps; method = "*" = every method
interface = "IWICBitmapDecoder"
method = "Initialize"
reason = "wincodec.h: the decoder keeps pIStream per the COM default AddRef rule"
```

`share` / `transfer` emit `X impl unsafe Share;` / `X impl unsafe Transfer;` with the citation as
the `///` invariant (`E0863` requires one). `[[addref]]` needs a `reason` (the citation); never
list a callee that keeps pointers uncounted (D3D12 command lists and queues). Entries that name
nothing bound, or a method with no borrowed interface argument, are reported in the output, not
dropped.

Both inputs are untrusted. The overlay reader refuses files over 8 MiB, arrays over 262144 entries,
strings over 1024 bytes or with control characters, unknown keys and duplicate entries.
`vk_overlay.py` refuses DOCTYPE / ENTITY declarations (no entity expansion), documents over 64 MiB,
nesting deeper than 64 and more than 4 Mi elements. Each refusal writes nothing.

## Coming from C, C++, and Rust

| Concept | C (`CINTERFACE`) | C++ (`wil` / `ATL` / COM) | Rust (`windows-rs`) | Agni |
|---|---|---|---|---|
| Owned COM pointer | `IFoo*` + manual `Release()` | `wil::com_ptr<IFoo>` / `CComPtr<IFoo>` | `IFoo` (smart ptr with `Clone`/`Drop`) | `Com<IFoo>` (`clone` = `AddRef`, `drop` = `Release`) |
| `QueryInterface` | `p->lpVtbl->QueryInterface(p, &IID_IBar, &q)` | `ptr.query<IBar>()` | `foo.cast::<IBar>()` | `foo.cast<IBar>()` (`Com<IBar> fails HResult`) |
| Interface borrow | `IFoo*` | `IFoo*` | `&IFoo` / `Param<IFoo>` | `foo.get(): &IFoo` (sealed non-`Copy` struct) |
| Adopt raw pointer | N/A | `com_ptr::attach(p)` | `Interface::from_raw(p)` | `Com<T>.from_raw(p)` (`unsafe`, no `AddRef`) |
| `BSTR` string | `SysAllocStringLen` / `SysFreeString` | `_bstr_t` / `wil::unique_bstr` | `BSTR` (`windows::core::BSTR`) | `std::os::windows::bstr::Bstr` |
| Apartment lifetime | `CoInitializeEx` / `CoUninitialize` | RAII `COINIT` scope guard | Manual FFI or wrapper guard | `ole::initialize(): Apartment` |
| Thread safety | Undocumented in headers | Manual / `CoMarshalInterface` | Manual `Send`/`Sync` or `AgileReference` | `[[interface]]` overlay -> `impl unsafe Share`/`Transfer` |
| Customizing bindings | Edit headers / hand wrappers | MIDL + C++/WinRT projections | `windows-bindgen` metadata | `agni bind-c --com --overlay FILE.toml` |

## Counter-Intuitive Behavior & Watch-Outs

1. **`Apartment` drop order vs `Com<T>` lifetime (`ole.agni`).**
   `Apartment` (`ole::initialize()`) is neither `Share` nor `Transfer` (enforced by a zero-sized `thread_bound: u8*[0]` field), so `CoUninitialize()` always runs on the initializing thread. However, `Com<T>` does **not** hold a `from` borrow of `Apartment`. If `Apartment` drops *before* a `Com<T>` handle in the same scope, the `Com<T>` destructor calls `Release()` after `CoUninitialize()` has torn down COM and potentially unloaded in-process servers. Always declare `let apartment = try ole::initialize();` **first** in scope so reverse drop order releases every `Com<T>` before `CoUninitialize()`.
2. **`from_raw` / `into_raw` / `as_raw` / `adopt_out` refcount traps.**
   - `Com<T>.from_raw(p)` **does not call `AddRef`**: it assumes `p` already carries `+1` reference count (for example, from an `[out]` parameter). Passing a borrowed pointer causes a double-`Release` use-after-free when `Com<T>` drops.
   - `c.into_raw()` yields `T*` without calling `Release()` (using `memory_core::forget`), transferring responsibility to the caller; `c.as_raw()` borrows `T*` without `AddRef`, so `c` must outlive all uses of the raw pointer.
   - `Com<T>.adopt_out(hr, out)` fails with `hr` when `hr < 0`, **and** fails with `E_POINTER` when `hr >= 0` (`S_OK`/`S_FALSE`) yet the callee left `out` as `null`!
3. **Uncounted interface parameters (`SetPipelineState`) stay `unsafe fn`.**
   SAL `_In_ Y*` only says the callee reads `Y*`—it does not say whether the callee stores `Y*` past the call without calling `AddRef` (which D3D12 command lists do). `agni bind-c --com` keeps any wrapper taking an interface argument as `pub unsafe fn` unless an overlay `[[addref]]` entry explicitly attests with `reason` that the callee calls `AddRef`.
4. **`Bstr` keeps embedded NULs and treats `null` as empty—unlike `c"..."` and `w"..."`.**
   While `c"a\0b"` and `w"a\0b"` fail at compile time with `E0010` and `WString.from` fails at runtime with `NulError`, `Bstr.from_units` preserves interior `0` code units because `Bstr.len()` reads the `u32` byte-count prefix stored at `p - 2` `u16` words (capped at `MAX_UNITS = 2147483647`). Empty `units` produces a `null` `BSTR` (`is_empty() == true`), and `Bstr.to_string()` converts unpaired UTF-16 surrogates to `U+FFFD` lossily while `units()` / `view()` keep the raw units. Unlike `Com<T>`, `Bstr` is always `Share` + `Transfer` because the OLE string allocator is thread-safe.
5. **Overlay reader strictness.**
   `agni bind-c --overlay` refuses unknown keys (so typos never silently drop a safety rule), rejects entries above 1,024 bytes or containing non-printable/control characters, and warns/reports any `[[status]]`, `[[single]]`, `[[address]]`, or `[[addref]]` entry that matched nothing in the bound header.
6. **Agni-implemented COM objects (`com::new_object` / `com::new_owner`) require `T: Share + Transfer`.**
   COM callers may invoke vtable slots from multiple threads and trigger the final `Release()` on any thread. The runtime reference counter rejects overflow past `MAX_OBJECT_REFS` (`2147483647`) and aborts on `AddRef` or `Release` after the count has reached zero (including re-entrant `Release` from inside `T`'s destructor).
7. **Platform-neutral `com` check vs Windows-only `ole` / `bstr` linking.**
   `std::os::windows::com` keeps `Guid`, `HResult`, `Interface`, and `Com<T>` available on non-Windows targets (without linking extra libraries; `HResult.message()` simply returns `""` off Windows). Importing `std::os::windows::ole` or `std::os::windows::bstr` links `ole32` / `oleaut32`, and `agni bind-c --com` operates on Windows targets only.

```agni run expect-exit=0
module native::com_helpers;

import std::os::windows::com;

fn check_guid_and_status(): i32 fails com::HResult {
    let a = com::IUnknown::iid();
    let b = com::Guid {
        data1: 0,
        data2: 0,
        data3: 0,
        data4: [192, 0, 0, 0, 0, 0, 0, 70],
    };
    if (!a.equals(&b)) {
        return ok(1);
    }
    let code = try com::check(com::S_FALSE);
    if (code != 1) {
        return ok(2);
    }
    let st = try com::status(com::S_OK);
    if (st.failed() || st.code() != 0) {
        return ok(3);
    }
    return ok(0);
}

fn main(): i32 {
    return match check_guid_and_status() {
        ok(rc) => rc,
        err(_e) => 9,
    };
}
```
