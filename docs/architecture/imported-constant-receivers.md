# Method calls on imported constants

> Status — implemented. Reviewed at `89336185a`.

An item import binds the same constant as a qualified path. A call such as
`REACH.ceil()` should resolve the same way as `scale::REACH.ceil()`, even
when an alias or a public re-export changes the local spelling.

The parser leaves a dotted call ambiguous because a type can also own a
method. During qualification, check the imported declaration kind before
trying type lookup. For a constant, reuse the method call on a value that
the checker already builds for a qualified constant. Keep method type
arguments on the call. Type arguments on the receiver still require a type.

A local binding or generic type parameter takes precedence. Import and method checks
still enforce visibility. Tests compare direct, aliased and qualified calls,
including a shadowing parameter and a static call through a type alias.
