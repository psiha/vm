# psi::vm

[![Build & Test](https://github.com/psiha/vm/actions/workflows/gh-actions.yml/badge.svg?branch=master)](https://github.com/psiha/vm/actions/workflows/gh-actions.yml)
[![License](https://img.shields.io/badge/license-BSL--1.0-blue.svg)](https://www.boost.org/LICENSE_1_0.txt)
[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/compiler_support)

**Cross-platform virtual memory primitives, in-place-expandable containers, and copy-on-write abstractions for C++23.**

Provides direct access to low-level OS capabilities that `std::allocator` and `std::vector` cannot express: `mremap`, placeholder-based section expansion, `mach_vm_remap`, kernel-level COW page sharing, and dirty page tracking — all behind a portable, zero-overhead abstraction layer.

---

## Virtual memory & mapping

Cross-platform abstractions over OS virtual memory and memory-mapped I/O:

- **Reserve / commit** — two-phase allocation with explicit control over physical page backing (Windows `VirtualAlloc`, POSIX `mmap` + `madvise`)
- **File mapping** — RAII mapped views with configurable access flags and sharing modes
- **In-place view expansion** — platform-specific strategies to grow a mapping without relocation:
  - Linux: `mremap()` — atomic, relocating, COW-safe
  - Windows: `NtAllocateVirtualMemoryEx` placeholder split/replace — guaranteed in-place growth with trailing placeholder over-reservation
  - macOS: `mach_vm_remap()` — zero-copy page transfer to a new region
- **Copy-on-write cloning** — kernel-level page sharing (not deep copy):
  - Windows: `PAGE_WRITECOPY` section views — kernel breaks COW per page on first write
  - POSIX file-backed: `dup(fd)` + `MAP_PRIVATE`
  - Linux anonymous: `memfd_create` + `MAP_PRIVATE` (true kernel COW, not memcpy)
  - macOS anonymous: `mach_vm_remap(copy=TRUE)`
- **Dirty page tracking** — detect which pages were modified since a COW snapshot:
  - Linux: `userfaultfd` WP_ASYNC (kernel 6.1+), soft-dirty fallback (`/proc/self/pagemap`)
  - Windows: `QueryWorkingSetEx` (batch, single syscall, detects COW via Shared→Private transition)
  - All platforms: node-level dirty flag fallback
- **Shared memory** — IPC-ready shared memory objects
- **Page protection** — read/write/execute control at page granularity
- **Alignment utilities** — `commit_granularity`, `reserve_granularity`, page-size queries

---

## Containers

### Design

The container system is built on a single **`vector<Storage, Growth>`** class template with two orthogonal parameters:

- **`Storage`** — how memory is allocated and mapped (heap, stack, memory-mapped file, SBO hybrid)
- **`Growth`** — capacity expansion policy: `geometric_growth{num, den}` (default `{3,2}` = 1.5x; `{1,1}` = exact-fit)

`vector<Storage, Growth>` provides the full standard interface (push_back, insert, erase, iterators, copy/move semantics). Storage provides raw memory management. Growth controls when and how much to over-allocate. The three concerns are fully orthogonal.

### Storage backends

| Storage | Description |
|---------|-------------|
| `heap_storage<T>` | Heap-allocated array with pluggable allocator (default: `mimalloc` on Windows/macOS, `crt` on Linux). Supports `heap_options` for capacity caching, geometric growth, and alignment |
| `thin_storage<T, sz_t, Header>` | One pointer wide: the size, and optionally a header of yours, are in front of the elements in the same heap block; the capacity is the allocator's usable size. Null while there is no block |
| `fixed_storage<T, N>` | Inline (stack) array with compile-time capacity bound. Configurable overflow handler |
| `sbo_hybrid<T, N>` | Small Buffer Optimization: inline stack buffer with automatic heap spill on overflow. Three compile-time union-based layout modes (*embedded*, *compact*, *compact_lsb*). All layouts are trivially relocatable when T is |
| `vm_storage<T>` | Persistent storage via memory-mapped files or shared memory, with configurable headers, COW cloning, and kernel-level in-place expansion |
| `mmap_threshold_storage<T, sz_t, threshold>` | A `heap_storage` while the elements take fewer than `threshold` bytes (128 KiB by default), an anonymous `vm_storage` once it grows to it (one copy), which it keeps until freed: shrinking releases pages of the mapping, it never moves back to the heap. For a container that should grow without copying and release its memory immediately once large, under an allocator that does neither for such blocks (mimalloc's realloc always copies; it purges freed blocks of up to 32 MiB only after a delay). Data, size and capacity are cached in the storage itself, so the hot path does not depend on which storage is active. Requires trivially moveable `T`; is trivially moveable itself |

### Convenience aliases

| Alias | Definition | Description |
|-------|-----------|-------------|
| `heap_vector<T>` | `= vector<heap_storage<T>>` | Heap-allocated vector. Unlike `std::vector`, supports in-place expansion via allocator `expand` / `_expand` / `mi_expand` — avoids the double-allocation + element-wise move inherent to `std::vector`'s limited allocator interface. Works with all element types |
| `thin_vector<T, sz_t, Header>` | `= vector<thin_storage<T, sz_t, Header>>` | A vector that takes one pointer in its owner, for vectors of which there are many, most of them empty or short. `containers/fwd.hpp` names it, and `box<T>` (a heap-held value), for elements that are only declared |
| `fc_vector<T, N>` | `= vector<fixed_storage<T, N>>` | Fixed-capacity inline vector (`inplace_vector`-like) |
| `vm_vector<T>` | `= vector<vm_storage<T>>` | VM-backed persistent vector with exact-fit growth (`{1,1}`). Supports file-backed and anonymous mappings, COW cloning, and kernel-level in-place expansion via `mremap` / placeholders / `mach_vm_remap` |
| `mmap_threshold_vector<T, sz_t, threshold>` | `= vector<mmap_threshold_storage<T, sz_t, threshold>>` | Heap block below the threshold, its own mapping above it (see `storage/mmap_threshold.hpp` for when that pays) |
| `small_vector<T, N>` | `= vector<sbo_hybrid<T, N>>` | Inline (stack) buffer with heap spill. Three layout modes: *embedded* (default, sz_ packed inside union), *compact* (MSB tag), *compact_lsb* (LSB tag, optimal LE addressing). Layout auto-selected or explicitly configured via `sbo_options` |
| `strided_vector<T, MaxStride>` | — | Vector of runtime-fixed-extent entries: each entry is `stride` consecutive `T`s in a flat contiguous buffer, exposed via a deep-copy proxy reference. `MaxStride` (default 64) bounds the stride at compile time, from which the stride integer type and value_type storage are derived automatically. Supports `std::sort`, `std::reverse`, `std::rotate`, and other permuting algorithms via `iter_swap` / `iter_move` customization points |

### Filling a value once, under readers

One thread can fill a `box`, a `thin_vector` or a `heap_vector` while other threads check it, without a lock or a separate flag. Its pointer is the flag: null means not filled.

| Type | Check | Fill |
|------|-------|------|
| `box<T>` | `!b.empty( std::memory_order_acquire )` | `b.publish( std::move( source ) )` |
| `thin_vector`, `heap_vector` | `v.data( std::memory_order_acquire ) != nullptr` | `v.publish( std::move( source ) )` |

```cpp
mutable std::mutex       mutex_;
mutable heap_vector<int> values_;

std::span<int const> values() const
{
    if ( !values_.data( std::memory_order_acquire ) )
    {
        std::lock_guard const lock{ mutex_ }; // one builder at a time
        if ( !values_.data( std::memory_order_relaxed ) )
            values_.publish( compute() );
    }
    return values_; // plain reads
}
```

- After a check with `std::memory_order_acquire` that finds the value, everything in it can be read with plain accesses. With `std::memory_order_relaxed` the check only answers the question. After a check that finds nothing, nothing else, such as the size of a vector, may be read.
- `publish( source )` is `assign( source, std::memory_order_release )`. For `seq_cst` use `assign` with that order. `publish` has no order that could be left out, while a vector's `assign` without its order compiles and is not safe under readers.
- The check takes `relaxed`, `acquire` or `seq_cst`, and `assign` takes `release` or `seq_cst`. Anything else is a programming error, which is asserted.
- **A vector is filled while it has a block**, and `publish` gives it one also when there are no elements. An operation that releases memory or exchanges blocks, such as `shrink_to_fit()`, can take the block away. The comment of `assign( vector &&, std::memory_order )` in `vector.hpp` lists which operations keep the block and which can lose it. A copy of an empty vector need not have a block, so fill the copy with `publish` too. Once there are no readers, `v = vector_type{}` makes a vector not filled again.
- Only a target that is not filled can be filled. That is a precondition: it is asserted, and without assertions breaking it is undefined behaviour. While there are readers a filled value may not be changed, replaced, moved from or destroyed: no memory order says when the last reader is done with the old one.
- What the value contains does not become thread safe.
- `fc_vector`, `small_vector`, `mmap_threshold_vector` and `vm_vector` have no single pointer that could decide, so neither `publish` nor the `assign` with an order compiles for them. A `box` of one works.

### Allocators

All heap-based storage uses allocators derived from the `allocator_base<Derived, T, sz_t>` CRTP base, which provides the [N2045](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2006/n2045.html) "Version 2" allocator interface (`allocation_command`, `allocate_at_least`, single-node allocation, and generic resize dispatch).

| Allocator | Backend | In-place expand | Notes |
|-----------|---------|:-:|-------|
| `crt_allocator` | `malloc`/`realloc` | MSVC `_expand` | Default on Linux (glibc). MSVC `_expand` enables in-place growth & shrink |
| `mimalloc_allocator` | [mimalloc](https://github.com/microsoft/mimalloc) | `mi_expand` | Default on Windows & macOS. Best overall throughput |
| `mi_scoped_heap_allocator` | mimalloc scoped heap | `mi_expand` | Routes through a thread-local `mi_heap_scope` RAII guard for pooled allocation. All allocations freed atomically on scope exit, or transferred to default heap via `release()` |
| `dlmalloc_allocator` | dlmalloc from the Boost.Container library | `boost_cont_grow` | Optional (CMake: `PSI_VM_DLMALLOC`). Good in-place growth, guaranteed in-place shrink |
| `jemalloc_allocator` | [jemalloc](https://github.com/jemalloc/jemalloc) | `je_xallocx` | Optional |
| `tcmalloc_allocator` | [tcmalloc](https://github.com/google/tcmalloc) | `tc_realloc` | Optional |

Boost.Container's `vector`, `flat_set`, `flat_map`, `deque` and `devector` accept these allocators too. Its `vector`, and so its flat containers, use `allocation_command` with them, because psi.vm's command flags (`allocation_flags`) have the values and the type of Boost.Container's. The `shrink_to_fit` of its `vector` releases memory only with an allocator that can shrink a block in place, because it must not move the block. Boost.Container's node based containers, `basic_string`, `stable_vector` and `small_vector` do not compile with these allocators.

`heap_storage<T, sz_t, Allocator>` takes an allocator either typed for `T` (it then counts elements) or typed for `std::byte` (it then counts bytes, like the default allocator: one allocator type serves every element type, `T` may be incomplete, and a stateful allocator's state is kept per storage). Every call that names a block's current size passes the capacity the storage caches for it, and `size( p, requested )` also gets the capacity the storage just asked for, which an allocator may use to bound its answer. The static `allocate_external` / `deallocate_external` exist only for stateless allocators.

### Type traits

| Trait | Header | Description |
|-------|--------|-------------|
| `is_trivially_moveable<T>` | `is_trivially_moveable.hpp` | Detects types safe for bitwise relocation (`memcpy`/`realloc`/`mremap`). Uses compiler builtins (P1144/P2786) when available, falls back to heuristics. User-specializable |
| `trivially_destructible_after_move_assignment<T>` | `trivially_destructible_after_move.hpp` | Can the moved-from husk's destructor be elided? Defaults to `is_nothrow_move_assignable_v<T> \|\| is_trivially_destructible_v<T>`. User-specializable for types that violate the heuristic (e.g., node-based containers with heap-allocated sentinel nodes) |

---

## Tree containers

| Container | Description |
|-----------|-------------|
| `b_plus_tree<K, Cmp>` | Cache-friendly B+ tree with linear-search-optimized leaves |

---

## Flat associative containers

A complete, compact [C++23 `std::flat_map`/`std::flat_set`](https://wg21.link/P0429R9) polyfill with extensions. See the detailed [comparison with libc++ and MS STL](doc/flat_container_comparison.md).

| Container | Description |
|-----------|-------------|
| `flat_set<K, Cmp, KC>` | Sorted unique set backed by a contiguous container |
| `flat_multiset<K, Cmp, KC>` | Sorted multiset variant |
| `flat_map<K, V, Cmp, KC, MC>` | Sorted unique map with separate key/value containers |
| `flat_multimap<K, V, Cmp, KC, MC>` | Sorted multimap variant |

Highlights:
- Inheritance-based deduplication — deducing-this based CRTP with maximum binary-level not just source-level code sharing and reuse
- Uses pdq sort (including the branchless variant) from Boost.Sort and its own stable merge, which allocates nothing and uses the spare capacity of the container as scratch storage
- Avoids the 'double not-less-than _and_ not-greater-than comparison' idiom to perform simple equivalence comparisons (using direct equality comparisons when safe to do so)
- Optimized bulk insert: append + sort tail + adaptive merge + dedup
- Optimizations at the micro/ABI level

### Extensions beyond C++23 `std::flat_*`

| Extension | Containers | Description |
|-----------|------------|-------------|
| `nth(n)` | all | Returns an iterator to the *n*-th element (like `begin() + n` but named, matching Boost.Container) |
| `index_of(it)` | all | Returns the positional index of an iterator (inverse of `nth`) |
| `emplace_back(key, args...)` | all | Unchecked sorted append — O(1) insertion when the caller guarantees the key is ≥ all existing keys (debug-asserted). Returns a reference to the inserted element. Ideal for building containers from pre-sorted data |
| `merge(source)` | all | Transfer elements from another container of the same type (matching Boost.Container) |
| `reserve(n)` | all | Pre-allocate storage for *n* elements |
| `shrink_to_fit()` | all | Release excess capacity |
| `keys()` | all | Direct `const` access to the underlying key container. Note: `std::flat_set` does **not** provide `keys()` — only `std::flat_map` does — so this is an 'API uniformization' extension for sets |
| `values()` | maps | Direct-and-safe mutable access to values as a span (TODO a subrange to also cover deques) |
| `lower_bound_from(pos, key)` | all | Forward-restricted `lower_bound` that searches `[pos, end)` only. Precondition (unchecked): `key`'s true lower-bound is at-or-after `pos`. Intended for correlated lookups where the smaller key's landing iterator is, by construction, at-or-before the larger key — e.g. looking up both `(A, B)` and `(B, A)` in a map keyed by a composite pair: do `lower_bound(min_key)` first, then `lower_bound_from(firstIt, max_key)` to skip the top-of-tree comparisons the first walk already performed. Hint-both-sides / straddle semantics can be layered on top by the caller when the precondition isn't trivially established. |

#### Iterator categories

Unlike `std::flat_set` (whose iterators are `random_access_iterator` in libc++ due to a protective wrapper), `psi::vm` flat_*set containers expose the strongest iterator category the underlying container supports — no wrapping overhead.

---

## Compiler & platform support

| Compiler | Platform | Standard library | CI | Notes |
|----------|----------|------------------:|:--:|-------|
| Clang 21+ | Linux | libc++ | :white_check_mark: | `-std=gnu++2c` |
| Clang-CL 20+ | Windows | MS STL | :white_check_mark: | MSVC ABI, Clang frontend |
| Apple Clang | macOS (ARM64) | libc++ | :white_check_mark: | Latest Xcode |
| GCC 15+ | Linux | libstdc++ | :white_check_mark: | `-std=gnu++2c` |
| MSVC 19.x+ | Windows | MS STL | :white_check_mark: | `/std:c++latest` |

All configurations are tested in both **Debug** and **Release** builds.

---

## Building

### Requirements

- **CMake** 3.27+
- **C++23**-capable compiler (see table above)
- **Ninja** (recommended) or Visual Studio generator
- Dependencies are fetched automatically via [CPM.cmake](https://github.com/cpm-cmake/CPM.cmake)
- Windows: `NTDDI_VERSION` is `0x0A00000E` or newer. Set `PSI_VM_NTDDI_VERSION` before adding psi.vm to require a newer version

### Quick start

```bash
# Linux / macOS (Clang)
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=clang++
cmake --build build --config Release

# Linux (GCC)
cmake -B build -G Ninja -DCMAKE_CXX_COMPILER=g++
cmake --build build --config Release

# Windows (MSVC)
cmake -B build
cmake --build build --config Release

# Windows (Clang-CL)
cmake -B build -T ClangCL
cmake --build build --config Release

# Run tests
cmake --build build --target vm_unit_tests
ctest --test-dir build/test --build-config Release --output-on-failure
```

### CMake integration (CPM)

```cmake
CPMAddPackage("gh:psiha/vm@master")
target_link_libraries(your_target PRIVATE psi::vm)
```

There are two library targets:

| Target | Contents |
|--------|----------|
| `psi::vm` | The whole library. It links `psi::vm_containers`. |
| `psi::vm_containers` | The containers that do not map memory (`vector`, `heap_vector`, `fc_vector`, `small_vector`, `strided_vector`, the flat maps and sets, ...), their allocators and their error functions. `vm_vector`, `mmap_threshold_vector` and `b_plus_tree` are built on memory mapping and need `psi::vm`. |

### Containers only

A project that needs only the containers asks for a containers only configure:

```cmake
CPMAddPackage(URI "gh:psiha/vm#master" OPTIONS "PSI_VM_CONTAINERS_ONLY ON")
target_link_libraries(your_target PRIVATE psi::vm_containers)
```

A build tree contains psi.vm only once, so the choice holds for the whole project: do not turn the option on if any part of the project needs `psi::vm`.

Such a configure:

- downloads only `psiha/build`, `psiha/config_ex`, `psiha/std_fix` and six Boost libraries (`assert`, `config`, `integer`, `sort`, `static_assert`, `type_traits`), and uses only their headers;
- compiles one source file, `src/containers/errors.cpp`;
- sets no compiler or linker flag, global definition or standard library, so Clang on Linux keeps whichever standard library the project uses. The target itself asks for C++23.

The target also defines the allocation overcommit policy macros, unless the project uses the build options of `psiha/build`, which define them already. Set `PSI_MALLOC_OVERCOMMIT_POLICY` (`Disabled`, `Partial` or `Full`) before adding psi.vm to choose a policy other than the platform's default. A failed allocation throws `std::bad_alloc`, but under `Full` it ends the program with a message.

Some headers need a library that this configure does not provide. The project has to supply it:

- `allocators/dlmalloc.hpp` needs the compiled Boost.Container library. A project that defines the `Boost::container` target and sets `PSI_VM_DLMALLOC` before adding psi.vm gets it linked;
- the mimalloc, jemalloc and tcmalloc allocators need their allocator's library. For mimalloc to become the default allocator of `heap_vector`, define the `mimalloc-static` target and set `PSI_VM_MIMALLOC` before adding psi.vm;
- `sort_keys_radix.hpp` offers Boost.Sort's radix sort only when Boost.Range and its dependencies are also on the include path, which `psi::vm` provides.

---

## Project structure

```
include/psi/vm/
├── allocators/             Allocator backends
│   ├── allocator_base.hpp  N2045 V2 CRTP base (allocation_command, allocate_at_least, resize)
│   ├── default_allocator.hpp default_allocator (what the containers use unless told otherwise)
│   ├── crt.hpp             CRT malloc/realloc allocator
│   ├── mimalloc.hpp        Microsoft mimalloc allocator
│   ├── mi_scoped_heap.hpp  Scoped-heap allocator (pooled allocation with bulk free)
│   ├── dlmalloc.hpp        dlmalloc allocator
│   ├── jemalloc.hpp        jemalloc allocator
│   └── tcmalloc.hpp        Google tcmalloc allocator
├── containers/
│   ├── storage/            Storage backends for vector<Storage>
│   │   ├── heap.hpp        heap_storage (heap-allocated, pluggable allocator)
│   │   ├── thin.hpp        thin_storage (heap block holding its own size and a header)
│   │   ├── mmap_threshold.hpp mmap_threshold_storage (heap block below a size threshold, a mapping above)
│   │   ├── fixed.hpp       fixed_storage (inline, compile-time capacity)
│   │   └── sbo_hybrid.hpp  sbo_hybrid (inline buffer + heap spill, 3 layout modes)
│   ├── fwd.hpp             Declarations of vector, thin_vector and box
│   ├── ordered_pointer.hpp Load and store of an owner's pointer with a memory order
│   ├── box.hpp             box<T> (one value on the heap, copied with its owner)
│   ├── vector.hpp          vector<Storage, Growth> unified template
│   ├── heap_vector.hpp     heap_vector<T> type alias (= vector<heap_storage<T>>)
│   ├── thin_vector.hpp     thin_vector<T> type alias (= vector<thin_storage<T>>)
│   ├── fc_vector.hpp       fc_vector<T,N> type alias (= vector<fixed_storage<T,N>>)
│   ├── vm_vector.hpp       vm_vector<T> (memory-mapped storage)
│   ├── small_vector.hpp    small_vector<T,N> type alias (= vector<sbo_hybrid<T,N>>)
│   ├── strided_vector.hpp  strided_vector<T, MaxStride> — vector of runtime-strided entries with proxy reference
│   ├── is_trivially_moveable.hpp       Trivial relocatability trait + stdlib specializations
│   ├── trivially_destructible_after_move.hpp  Moved-from destructor elision trait + stdlib specializations
│   ├── growth_policy.hpp   geometric_growth configurable growth factor
│   ├── b+tree.hpp          B+ tree
│   └── flat_*.hpp          Flat associative containers (set, map, multi*)
├── mapped_view/            RAII memory-mapped view wrappers
├── mapping/                File & memory mapping primitives
├── mappable_objects/       File handles, shared memory objects
├── handles/                Cross-platform OS handle abstractions
├── flags/                  Access, protection, construction policy flags
├── allocation.hpp          Reserve/commit allocation
├── page_size.hpp           Page size and allocation granularity constants (no OS headers)
├── align.hpp               Alignment utilities
├── protection.hpp          Memory protection flags
└── span.hpp                Strongly-typed memory spans

src/                        Platform-specific implementations (win32/posix)
test/                       Google Test suite
doc/                        Technical documentation & analyses
psi_vm.natvis               Visual Studio debugger visualizers
psi_vm_lldb.py              LLDB Python pretty-printers
psi_vm_gdb.py               GDB Python pretty-printers
```

---

## Dependencies

Fetched automatically at configure time via CPM.cmake (a [containers only](#containers-only) configure fetches a subset):

| Dependency | Version | Purpose |
|-----------|---------|---------|
| [Boost](https://www.boost.org/) | 1.90.0 | `core`, `assert`, `integer`, `sort`, `stl_interfaces` |
| [Boost.Container](https://github.com/boostorg/container), with Intrusive and Move | 1.90.0 | Tests, and the dlmalloc allocator backend (OFF by default, CMake: `PSI_VM_DLMALLOC`) |
| [psiha/config_ex](https://github.com/psiha/config_ex) | master | Configuration utilities |
| [psiha/std_fix](https://github.com/psiha/std_fix) | master | C++ standard library fixes/extensions |
| [psiha/err](https://github.com/psiha/err) | master | Error handling |
| [psiha/build](https://github.com/psiha/build) | master | Build infrastructure |
| [Google Test](https://github.com/google/googletest) | 1.15.2 | Testing (test target only) |
| [mimalloc](https://github.com/microsoft/mimalloc) | latest | Allocator backend (ON by default, CMake: `PSI_VM_MIMALLOC`) |
| [jemalloc](https://github.com/jemalloc/jemalloc) | — | Allocator backend (OFF by default, CMake: `PSI_VM_JEMALLOC`) |
| [tcmalloc](https://github.com/google/tcmalloc) | — | Allocator backend (OFF by default, CMake: `PSI_VM_TCMALLOC`) |

---

## Debugger support

| Debugger | File | Integration |
|----------|------|-------------|
| **Visual Studio** | [`psi_vm.natvis`](psi_vm.natvis) | Auto-loaded via CMake `target_sources`. Covers all vector types (heap, fixed, sbo_hybrid), flat containers, B+ tree, and `pass_in_reg` |
| **LLDB** | [`psi_vm_lldb.py`](psi_vm_lldb.py) | `command script import /path/to/psi_vm_lldb.py` (add to `~/.lldbinit` or VSCode CodeLLDB `initCommands`) |
| **GDB** | [`psi_vm_gdb.py`](psi_vm_gdb.py) | `source /path/to/psi_vm_gdb.py` (add to `~/.gdbinit` or VSCode cppdbg `setupCommands`) |

All three debugger integrations support the same container types with layout-aware visualization for `small_vector`'s three union-based layouts (embedded, compact_lsb, compact).

---

## Documentation

- [Flat container comparison: psi::vm vs libc++ vs MS STL](doc/flat_container_comparison.md) — detailed architectural, codegen, and compliance analysis
- [B+ tree lower_bound optimization](include/psi/vm/containers/BTREE_LOWER_BOUND_OPTIMIZATION.md)
- [Transparent huge pages for memory backed storage](doc/huge_pages.md) — what `huge_pages::yes` and `PSI_VM_HUGE_PAGE_MAX_COVERAGE` do, what they cost, and when they pay

---

## Sponsors (past and present)

[Farseer](https://farseer.com) · [Microblink](https://microblink.com)

---

## License

[Boost Software License 1.0](https://www.boost.org/LICENSE_1_0.txt)

Copyright &copy; 2011 &ndash; 2026 Domagoj Šarić. All rights reserved.
