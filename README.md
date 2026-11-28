# Encore platform

This is an internal system refrain selected by an Encore target kit. User
packages cannot depend on `sys@platform` directly; public platform APIs are
provided by `std`.

The package contains target-specific IO, filesystem, process, thread, clock,
synchronization and runtime implementations. It has no TCP, TLS or HTTP backend.
Networking is provided by the separate `network` package and HTTP by `http`.
Content hashing uses a portable SHA-256 implementation without OpenSSL.
