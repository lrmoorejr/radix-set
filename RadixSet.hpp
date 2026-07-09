#pragma once

/*
 * Copyright 2026 L. Richard Moore Jr.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <iostream>
#include <new>
#include <stdexcept>
#include <string>
#include <string.h>
#include <type_traits>
#include <utility>
#include <vector>

// Ensure.hpp is an optional dependency: if it's available (either as part of this
// checkout or vendored alongside this header), use its ensure()/throw_if() for a
// formatted diagnostic on failure; otherwise fall back to equivalent local
// implementations so this header still works standalone.
#if __has_include("commons/Ensure.hpp")
	#include "commons/Ensure.hpp"
#elif __has_include("Ensure.hpp")
	#include "Ensure.hpp"
#else
	// Guard against Ensure.hpp having already been included under a path our
	// __has_include checks above don't know about (e.g. vendored elsewhere as
	// "3rdparty/Ensure.hpp") -- COMMONS_ENSURE_HPP is defined by Ensure.hpp
	// itself, so this still catches that case even under an unknown filename.
	// (throw_if is a function template, not a macro, so #ifndef can't guard
	// it directly -- redefining it without this check would be a hard error.)
	#if !defined(COMMONS_ENSURE_HPP) && !defined(ensure)
		#define ensure(condition, ...) assert((condition))
	#endif
	// A second guard (distinct from COMMONS_ENSURE_HPP) covers the case where two
	// headers using this same standalone fallback are included together.
	#if !defined(COMMONS_ENSURE_HPP) && !defined(COMMONS_THROW_IF_FALLBACK_DEFINED)
	#define COMMONS_THROW_IF_FALLBACK_DEFINED
	template<class T, class... Args>
	constexpr inline void throw_if(bool condition, Args&&... args) {
		if (condition)
			throw T(std::forward<Args>(args)...);
	}
	#endif
#endif

// BoundedVector.hpp is an optional dependency, used only as a performance
// optimization for the iterator over fixed-length keys (see Iterator): when a
// Key encodes to a fixed number of bytes (any arithmetic key), the iterator's
// traversal stack and reconstructed-key buffer have a provable compile-time
// size bound, so they can live in a heap-free BoundedVector instead of
// std::vector -- making find()/lower_bound()/upper_bound() fully
// allocation-free for those keys. If BoundedVector.hpp isn't available (a
// bare standalone checkout that hasn't vendored it), the iterator falls back
// to std::vector for every key type, so this header still works standalone;
// only the fixed-length-key allocation optimization is lost. Variable-length
// keys (e.g. std::string) use std::vector regardless, since their depth is
// unbounded and BoundedVector cannot grow.
#if __has_include("commons/BoundedVector.hpp")
	#include "commons/BoundedVector.hpp"
	#define RADIXSET_HAVE_BOUNDED_VECTOR 1
#elif __has_include("BoundedVector.hpp")
	#include "BoundedVector.hpp"
	#define RADIXSET_HAVE_BOUNDED_VECTOR 1
#else
	#define RADIXSET_HAVE_BOUNDED_VECTOR 0
#endif

// RadixSet::checkInvariants()/RadixSetNode::checkInvariants() -- an O(node
// count) recursive structural self-check -- are opt-in, compiled only when
// RADIXSET_ENABLE_INVARIANT_CHECKS is defined before this header is
// included. This is a separate gate from NDEBUG/ensure(): a plain debug
// build (no NDEBUG) still doesn't pay for the walk unless this macro is
// also defined, so library users never pay for it, even in their own debug
// builds -- only test code that opts in does. RadixSet-test.cpp defines it
// before including this header and calls checkInvariants() after every
// insert() in its stress tests, so a corrupting insert is caught at the
// exact call that caused it.

/// @cond INTERNAL

// A block-based bump allocator that backs a single RadixSet's nodes. It never
// frees individual allocations -- the whole thing is released at once when
// the owning RadixSet is destroyed (or reset for reassignment). This suits
// RadixSet because its erase() is already a tombstone (nodes are never
// individually freed on erase), and it collapses the heap allocation per
// inserted key into occasional large block allocations -- the dominant cost
// of insert(). Branch-pointer arrays are deliberately NOT arena-allocated:
// they stay on calloc/free so expandBranches() can release the old array
// each time it grows one, which would otherwise pile up as dead space in the
// arena (badly, for high-fan-out keys like doubles).
class RadixSetArena final {
	public:
		RadixSetArena() = default;
		~RadixSetArena() { reset(); }

		// Move-only: the arena uniquely owns its blocks, and copying is done at a
		// higher level (RadixSet's copy clones the tree into a fresh arena).
		RadixSetArena(const RadixSetArena&) = delete;
		RadixSetArena& operator=(const RadixSetArena&) = delete;
		RadixSetArena(RadixSetArena&& other) noexcept : head_(other.head_) { other.head_ = nullptr; }
		RadixSetArena& operator=(RadixSetArena&& other) noexcept {
			if(this != &other) {
				reset();
				head_ = other.head_;
				other.head_ = nullptr;
			}
			return *this;
		}

		// Releases every block. Safe to call repeatedly; leaves the arena empty
		// and reusable.
		void reset() noexcept {
			while(head_) {
				Block* next = head_->next;
				::free(head_);
				head_ = next;
			}
		}

		// Returns `bytes` of uninitialized storage aligned to `align` (a power of
		// two). Never returns null (aborts via ensure() on OOM, like the rest of
		// this header's allocation failures).
		void* allocate(size_t bytes, size_t align) {
			if(head_)
				if(void* p = tryBump(head_, bytes, align))
					return p;
			// Current block can't satisfy the request -- add a fresh one, sized
			// to the default unless this single request is larger. The + align
			// slack guarantees room to align the first allocation no matter where
			// malloc placed the block body.
			size_t usable = (bytes > DefaultBlockBytes ? bytes : DefaultBlockBytes) + align;
			Block* block = static_cast<Block*>(::malloc(sizeof(Block) + usable));
			ensure(block != nullptr, "RadixSetArena: out of memory");
			block->next = head_;
			block->used = 0;
			block->capacity = usable;
			head_ = block;
			void* p = tryBump(block, bytes, align);
			ensure(p != nullptr, "RadixSetArena: fresh block too small (unreachable)");
			return p;
		}

	private:
		struct Block {
			Block* next;
			size_t used;     // bytes handed out from the body so far
			size_t capacity; // usable bytes in the body
			// body bytes follow immediately after this header
		};

		static char* body(Block* b) noexcept {
			return reinterpret_cast<char*>(b) + sizeof(Block);
		}

		// Aligns b's bump cursor up to `align` and, if `bytes` still fit, hands
		// out that region and advances the cursor. Aligns the absolute address
		// (not just the offset) so it's correct regardless of the body's own
		// alignment. Returns nullptr if it doesn't fit.
		static void* tryBump(Block* b, size_t bytes, size_t align) noexcept {
			uintptr_t base = reinterpret_cast<uintptr_t>(body(b));
			uintptr_t aligned = ((base + b->used) + (align - 1)) & ~static_cast<uintptr_t>(align - 1);
			if(aligned + bytes > base + b->capacity)
				return nullptr;
			b->used = (aligned - base) + bytes;
			return reinterpret_cast<void*>(aligned);
		}

		static constexpr size_t DefaultBlockBytes = 64 * 1024;
		Block* head_ = nullptr;
};

// This class represents a node in the tree. It is similar in many respects
// to a "digital tree," except this tree is optimized for space (which helps
// with performance, too). Each node holds a portion of the key (Subkey) that
// is common to all of its children. This can be empty, if there is no common
// section, but you can imagine URL keys like "http://whatever" would all
// begin with "http://," so that would wind up in the root node, stored a
// single time. This results in a natural data compression.
//
// In addition to the common subkey, this node also contains branches to its
// children organized in an array that is indexed by the masked / shifted
// version of the next byte in the key. For example:

// Next byte: 0B01100101
// Shift: 2
// Mask: 12
// Index = (0B01100101 & 3) >> 2 = 1

// The shift / mask scheme minimizes the branch space required (a real digital
// tree would require 256 * sizeof(void*) for EVERY node), alleviates the
// need for any searching for the child node, and maintains sorted order.
//
// RadixSetNode operates purely on raw key bytes (see RadixSetKeyTraits below
// for how a Key gets turned into bytes) so the byte-shift/subkey-compression
// algorithm above is completely independent of Key -- unlike RadixMapNode
// (RadixSet's sibling in the map case), it needs no Value template parameter
// either: a set has nothing to store per key beyond whether it's present,
// which is exactly what `terminal` below records.
//
// RadixSetNode is an internal implementation detail of RadixSet (below) --
// nothing outside RadixSet.hpp is expected to name it directly, which is why
// this whole class, and the byte-encoding plumbing that follows it, are
// excluded from generated documentation.
class RadixSetNode final {
	public:
		// Nodes live in a RadixSetArena (see create()/createLeaf()), which owns
		// their memory and frees it wholesale, so operator delete must NOT
		// return memory to the global heap. It's a no-op: `delete node` (via
		// RadixSet's unique_ptr root and the recursive teardown in
		// ~RadixSetNode) still runs ~RadixSetNode to free branch arrays, but
		// leaves the node bytes for the arena to reclaim. There is intentionally
		// no matching operator new -- nodes are only ever created through the
		// arena factories below.
		void operator delete(void*) noexcept {}

		// Arena factories, replacing the old `new(subkeySize) RadixSetNode(...)`
		// allocation form. create() builds a non-terminal node (a branch point);
		// createLeaf() additionally marks it terminal (an actual member of the
		// set, not just a structural prefix). subkey storage is the
		// flexible-array tail, so a node needs sizeof(RadixSetNode) plus one
		// byte per subkey byte past the first (guarding the empty-key length-0
		// case against unsigned wrap).
		static RadixSetNode* create(RadixSetArena& arena, const unsigned char* key, size_t length) noexcept {
			size_t extra = length > 1 ? length - 1 : 0;
			void* memory = arena.allocate(sizeof(RadixSetNode) + extra, alignof(RadixSetNode));
			return new(memory) RadixSetNode(key, length);
		}
		static RadixSetNode* createLeaf(RadixSetArena& arena, const unsigned char* key, size_t length) noexcept {
			RadixSetNode* node = create(arena, key, length);
			node->terminal = true;
			return node;
		}

		// The single node constructor, used internally during insertion to build
		// the tree. Only ever called by create() above (via placement new into
		// arena memory).
		RadixSetNode(const unsigned char* key, const size_t length) noexcept;

		// Intentionally not virtual for performance reasons
		~RadixSetNode();

		// Raw owning pointers (branches) with no reference counting -- an
		// implicit copy would double-free. Use clone() for a real deep copy
		// instead.
		RadixSetNode(const RadixSetNode&) = delete;
		RadixSetNode& operator=(const RadixSetNode&) = delete;
		RadixSetNode(RadixSetNode&&) = delete;
		RadixSetNode& operator=(RadixSetNode&&) = delete;

		// Returns a deep copy of this node and its entire subtree, allocated
		// from arena.
		RadixSetNode* clone(RadixSetArena& arena) const;

		// RadixSetNode is an internal implementation detail of RadixSet -- these
		// members are public only so RadixSet and its nested iterator (which
		// needs direct access to branches/terminal/subkey to walk the tree) can
		// use them; nothing outside RadixSet.hpp is expected to name
		// RadixSetNode directly.

		// Here is how we insert / search the tree for keys. Returns the node
		// holding an exact match for the given key, or nullptr if the key was
		// never inserted (including if it only matches a structural branch-point
		// node that was never itself inserted).
		RadixSetNode* locate(const unsigned char* ks, size_t keyLength) noexcept;

		// For visual debugging, to make sure the tree is constructed properly.
		void dump() const noexcept;

		// For optimization purposes, I was interested in seeing the distribution
		// of subkey space allocated in the tree.
		void dumpSubkeySizes() const noexcept;

#ifdef RADIXSET_ENABLE_INVARIANT_CHECKS
		// Test-only (see the RADIXSET_ENABLE_INVARIANT_CHECKS comment near the
		// top of this file). Recursively validates every structural invariant
		// the tree's own algorithms rely on, aborting via ensure() at the
		// first violation found.
		void checkInvariants() const noexcept;
#endif

		// Internal routines used for insertion. They don't really need to be
		// separate methods -- it is just an organizational strategy to avoid
		// one enormous insert method.
		// Returns true if this was a fresh insert (the key was not already a
		// member), false if it was already present -- lets RadixSet track
		// size() in O(1) without a separate lookup.
		bool insert(RadixSetArena& arena, const unsigned char *key, const int length) noexcept;
		void expandBranches(RadixSetArena& arena, const unsigned char *key, const int keyLength) noexcept;
		void splitNode(RadixSetArena& arena, const unsigned char *ss, const int subkeyIndex, const unsigned char *ks, const int keyIndex, const int keyLength) noexcept;

		// Field order and widths are chosen to minimize the node header:
		// pointers and subkeyLength first, then the small fields packed
		// together (shift <= 7, mask <= 0xFF, and branchCount/branchSpace
		// <= 256 -- one slot per possible byte value -- so they never need
		// more than the widths below), and the flexible-array subkey last.
		RadixSetNode **branches = nullptr;

		// True if the key formed by the parents' subkeys concatenated with this
		// one has actually been inserted (and not since erased). Any node in
		// the tree may or may not be a leaf, so a node can legitimately be
		// non-terminal (a structural branch-point shared by two or more longer
		// keys, never itself inserted).
		bool terminal = false;

		// The portion of the key that this node manages. The prefix(es) are
		// managed by parent nodes, suffix(es) by children.
		size_t subkeyLength = 0;

		// Branch information
		uint16_t branchCount = 0;
		uint16_t branchSpace = 0;
		uint8_t shift = 0;
		uint8_t mask = 0;

		// The first byte of an arbitrary populated branch, valid whenever
		// branchCount > 0 (meaningless otherwise, left at 0). All populated
		// branches under a node are guaranteed to agree on their bits
		// outside mask -- that's what mask/shift are derived to capture --
		// so any one of them serves as a representative for that shared
		// pattern. insert()'s empty-slot fast path uses this to check
		// whether a new byte still fits the node's existing mask/shift
		// without scanning branches[] for a sibling to compare against.
		uint8_t referenceByte = 0;

		unsigned char subkey[1];
};

// Non-owning byte view used as the "encoded key" for std::string, whose bytes
// already compare correctly in lexicographic (byte) order with no transformation.
// A variable-length encoding: it advertises no staticCapacity, so the iterator
// treats keys encoded this way as unbounded-depth (std::vector traversal state).
struct RadixSetByteView {
	const unsigned char* bytes;
	size_t length;
	const unsigned char* data() const noexcept { return bytes; }
	size_t size() const noexcept { return length; }
};

// Owning fixed-size byte buffer used as the "encoded key" for arithmetic types,
// which need their bits transformed before they're byte-comparable (see
// RadixSetKeyTraits below). staticCapacity advertises the compile-time byte
// length: the iterator reads it to bound its heap-free traversal buffers (see
// RadixSetEncodedCapacity and Iterator). Any custom fixed-length encoding
// can opt into the same optimization simply by exposing a staticCapacity too.
template<size_t N>
struct RadixSetByteBuffer {
	static constexpr size_t staticCapacity = N;
	unsigned char bytes[N];
	const unsigned char* data() const noexcept { return bytes; }
	size_t size() const noexcept { return N; }
};

// Compile-time upper bound on a key's encoded byte length, or 0 if the encoding
// is variable-length/unbounded. Detected purely from whether the traits'
// Encoded type advertises a staticCapacity (RadixSetByteBuffer does,
// RadixSetByteView does not) -- so a user's own fixed-length Encoded type opts
// into the iterator's heap-free traversal just by exposing that member.
template<class Encoded, class = void>
struct RadixSetEncodedCapacity {
	static constexpr size_t value = 0;
};
template<class Encoded>
struct RadixSetEncodedCapacity<Encoded, std::void_t<decltype(Encoded::staticCapacity)>> {
	static constexpr size_t value = Encoded::staticCapacity;
};

// Byte-swaps an unsigned integer of any of the standard widths, reversing its
// byte order. Arithmetic keys need this so memcmp (which only ever compares
// byte-by-byte in ascending address order) agrees with their numeric order.
template<class Unsigned>
constexpr Unsigned radixSetByteSwap(Unsigned value) noexcept {
	if constexpr (sizeof(Unsigned) == 1)
		return value;
	else if constexpr (sizeof(Unsigned) == 2)
		return __builtin_bswap16(value);
	else if constexpr (sizeof(Unsigned) == 4)
		return __builtin_bswap32(value);
	else
		return __builtin_bswap64(value);
}

/// @endcond

/**
 * @brief Customization point mapping a Key type to a byte string that compares
 * correctly via `memcmp`/lexicographic byte order, matching Key's own natural
 * ordering.
 *
 * Built-in specializations below cover `std::string` and any integral or
 * floating-point type, so `RadixSet<Key>` works out of the box for those. To
 * support another Key type, specialize `RadixSetKeyTraits<Key>` yourself; a
 * specialization must provide:
 *  - `Encoded`: a type with `.data()` (returning `const unsigned char*`) and
 *    `.size()` (returning `size_t`) member functions exposing the encoded
 *    byte string. It may be a non-owning view (like the built-in
 *    `std::string` specialization) or an owning buffer (like the built-in
 *    arithmetic specialization) -- RadixSet only ever reads from it once,
 *    immediately after calling `encode()`.
 *  - `static Encoded encode(const Key&) noexcept`: encodes a key to bytes.
 *  - `static Key decode(const unsigned char* bytes, size_t length)`: the
 *    inverse of `encode()`, used to reconstruct a Key during iteration.
 *
 * @tparam Key The key type to encode/decode. The primary template is
 * intentionally left undefined (via a `static_assert` on instantiation) for
 * any Key without a specialization, so using an unsupported Key type is a
 * clear compile error rather than a wall of unrelated template errors.
 */
template<class Key>
struct RadixSetKeyTraits {
	static_assert(sizeof(Key) == 0,
		"RadixSetKeyTraits<Key> has no specialization for this Key type -- "
		"supported out of the box: std::string and arithmetic types "
		"(integral/floating point). Specialize RadixSetKeyTraits<Key> "
		"yourself to add support for another Key type.");
};

/**
 * @brief Built-in RadixSetKeyTraits specialization for `std::string` keys.
 *
 * A zero-copy view over the string's own bytes, which already compare
 * correctly in lexicographic order with no transformation needed.
 */
template<>
struct RadixSetKeyTraits<std::string> {
	/// The encoded-key type: a zero-copy view over the original string's bytes.
	using Encoded = RadixSetByteView;

	/**
	 * @brief Encodes key as a view over its own existing bytes; no copy.
	 *
	 * @param key String to encode.
	 * @return View over key's bytes.
	 */
	static Encoded encode(const std::string& key) noexcept {
		return Encoded{reinterpret_cast<const unsigned char*>(key.data()), key.size()};
	}

	/**
	 * @brief Reconstructs the original string from its encoded bytes.
	 *
	 * @param bytes Pointer to the encoded byte string.
	 * @param length Number of bytes at bytes.
	 * @return The decoded string.
	 */
	static std::string decode(const unsigned char* bytes, size_t length) {
		return std::string(reinterpret_cast<const char*>(bytes), length);
	}
};

/// @brief True for any integral or floating-point Key type; constrains the
/// arithmetic RadixSetKeyTraits specialization below.
template<class Key>
concept RadixSetArithmeticKey = std::is_integral_v<Key> || std::is_floating_point_v<Key>;

/**
 * @brief Built-in RadixSetKeyTraits specialization for any integral or
 * floating-point Key type.
 *
 * Encodes to a big-endian, byte-comparable bit pattern: unsigned integers via
 * a byteswap only, signed integers via a sign-bit flip then byteswap (the
 * standard signed-radix-sort trick), and floating-point types via a
 * sign-bit flip plus a full bit inversion for negative values (IEEE-754
 * sign-magnitude negatives otherwise sort backwards relative to their
 * magnitude) -- see encode()'s body for the reasoning behind each case.
 *
 * @note `0.0` and `-0.0` encode to different byte patterns and are therefore
 * treated as two distinct keys, unlike `std::set<double>` (whose default
 * `std::less` treats them as equivalent). This falls directly out of encoding
 * by raw bits and is intentional, not a bug.
 *
 * @note `NaN` keys are well-defined, not undefined behavior, but follow this
 * same raw-bit ordering rather than IEEE-754 comparison semantics (where NaN
 * is unordered and `NaN != NaN`): two NaNs with identical bits are the same
 * key, and any two NaNs with different bits (signaling vs. quiet, differing
 * payload, or differing sign) are distinct keys, ordered like every other key
 * by their encoded bytes. Concretely, this places negative NaNs below
 * `-infinity` (the smallest keys) and positive NaNs above `+infinity` (the
 * largest keys) -- the same total order IEEE-754-2008's `totalOrder`
 * predicate defines, and a direct consequence of encoding by raw bits rather
 * than a special case.
 */
template<RadixSetArithmeticKey Key>
struct RadixSetKeyTraits<Key> {
	/// Unsigned integer type of the same width as Key, used as the working type for the bit manipulation in encode()/decode().
	using Unsigned = std::conditional_t<sizeof(Key) == 1, unsigned char,
	                 std::conditional_t<sizeof(Key) == 2, uint16_t,
	                 std::conditional_t<sizeof(Key) == 4, uint32_t, uint64_t>>>;
	/// The encoded-key type: an owning byte buffer exactly sizeof(Key) bytes wide.
	using Encoded = RadixSetByteBuffer<sizeof(Key)>;

	/**
	 * @brief Encodes key to a big-endian, byte-comparable bit pattern (see
	 * this specialization's class documentation for the per-category
	 * transform).
	 *
	 * @param key Value to encode.
	 * @return The encoded bytes.
	 */
	static Encoded encode(Key key) noexcept {
		Unsigned bits;
		memcpy(&bits, &key, sizeof(Key));

		constexpr Unsigned signBit = Unsigned(1) << (sizeof(Unsigned) * 8 - 1);
		if constexpr (std::is_floating_point_v<Key>) {
			// IEEE-754: flip the sign bit, and if the value was negative (sign bit
			// now cleared), invert every other bit too -- sign-magnitude negatives
			// otherwise sort backwards relative to their magnitude.
			bits ^= signBit;
			if(!(bits & signBit))
				bits ^= static_cast<Unsigned>(~signBit);
		} else if constexpr (std::is_signed_v<Key>) {
			// Two's complement: flipping just the sign bit turns the native
			// ordering directly into unsigned/byte-comparable ordering.
			bits ^= signBit;
		}
		// Unsigned integral keys need no bit manipulation at all.

		Unsigned big = radixSetByteSwap(bits);
		Encoded result;
		memcpy(result.bytes, &big, sizeof(Key));
		return result;
	}

	/**
	 * @brief Reconstructs the original value from its encoded bytes; the
	 * inverse of encode().
	 *
	 * @param bytes Pointer to the encoded byte string.
	 * @return The decoded value.
	 */
	static Key decode(const unsigned char* bytes, size_t) noexcept {
		Unsigned big;
		memcpy(&big, bytes, sizeof(Key));
		Unsigned bits = radixSetByteSwap(big);

		constexpr Unsigned signBit = Unsigned(1) << (sizeof(Unsigned) * 8 - 1);
		if constexpr (std::is_floating_point_v<Key>) {
			if(!(bits & signBit))
				bits ^= static_cast<Unsigned>(~signBit);
			bits ^= signBit;
		} else if constexpr (std::is_signed_v<Key>) {
			bits ^= signBit;
		}

		Key key;
		memcpy(&key, &bits, sizeof(Key));
		return key;
	}
};

/**
 * @brief A sorted associative container -- a fast alternative to std::set for
 * simple, fixed-shape keys -- with a std::set-like surface.
 *
 * Built on a PATRICIA/radix-tree-style structure that compresses shared key
 * prefixes and uses an adaptive mask/shift branch scheme instead of a full
 * 256-way fan-out per node (an internal implementation detail; not part of
 * this class's public surface). A Key is turned into a byte string that
 * compares correctly via `memcmp` through RadixSetKeyTraits<Key>, which has
 * built-in specializations for `std::string` and any integral/floating-point
 * type; specialize RadixSetKeyTraits<Key> yourself to support another Key
 * type.
 *
 * Not supported: a comparator/allocator template parameter, thread-safety,
 * bidirectional iteration, or structural re-compression after erase() (erase
 * is a tombstone -- the entry is cleared but the tree's shape is not
 * rebalanced).
 *
 * Unlike `std::set`, `iterator` and `const_iterator` are the same type: a set
 * has nothing mutable to protect by distinguishing them (there's no stored
 * value to expose a non-const reference to -- only a Key, itself immutable
 * once inserted), so RadixSet doesn't bother with the distinction.
 *
 * @tparam Key Key type. Must have a RadixSetKeyTraits<Key> specialization
 * (built in for `std::string` and arithmetic types).
 */
template<class Key>
class RadixSet final {
	public:
		/**
		 * @brief Constructs an empty RadixSet.
		 */
		inline RadixSet() = default;

		/**
		 * @brief Deep-copies other, including its entire tree structure.
		 *
		 * @param other RadixSet to copy from.
		 */
		inline RadixSet(const RadixSet& other) : count_(other.count_) {
			if(other.root)
				root.reset(other.root->clone(arena_));
		}

		/**
		 * @brief Deep-copies other, replacing this RadixSet's current contents.
		 * Safe for self-assignment.
		 *
		 * @param other RadixSet to copy from.
		 * @return `*this`.
		 */
		inline RadixSet& operator=(const RadixSet& other) {
			if(this != &other) {
				// Tear down the current tree (frees branch arrays) before
				// releasing the arena its nodes live in, then clone other's
				// tree into the now-fresh arena.
				root.reset();
				arena_.reset();
				if(other.root)
					root.reset(other.root->clone(arena_));
				count_ = other.count_;
			}
			return *this;
		}

		/**
		 * @brief Move-constructs from other, leaving it empty.
		 */
		inline RadixSet(RadixSet&& other) noexcept
			: arena_(std::move(other.arena_)), root(std::move(other.root)), count_(other.count_) {
			other.count_ = 0;
		}

		/**
		 * @brief Move-assigns from other, leaving it empty.
		 *
		 * @return `*this`.
		 */
		inline RadixSet& operator=(RadixSet&& other) noexcept {
			if(this != &other) {
				// Order matters: tear down our current tree while our current
				// arena is still valid, THEN move-assign the arena (which frees
				// our old blocks and steals other's), THEN steal the root
				// pointer (which now lives in the moved-in arena). The
				// defaulted move-assign would move the arena first and leave
				// root dangling, so it's spelled out here.
				root.reset();
				arena_ = std::move(other.arena_);
				root = std::move(other.root);
				count_ = other.count_;
				other.count_ = 0;
			}
			return *this;
		}

		/**
		 * @brief Inserts key if not already present.
		 *
		 * @param key Key to insert.
		 * @return True if key was newly inserted; false if it was already present.
		 */
		inline bool insert(const Key& key) noexcept {
			auto encoded = RadixSetKeyTraits<Key>::encode(key);
			bool fresh;
			if(root == nullptr) {
				root.reset(RadixSetNode::createLeaf(arena_, encoded.data(), encoded.size()));
				fresh = true;
			} else {
				fresh = root->insert(arena_, encoded.data(), static_cast<int>(encoded.size()));
			}
			if(fresh)
				++count_;
			return fresh;
		}

		/**
		 * @brief True if key has been inserted and not since erased.
		 *
		 * @param key Key to check.
		 * @return True if key is present.
		 */
		inline bool contains(const Key& key) const noexcept {
			return locate(key) != nullptr;
		}

		/**
		 * @brief Current number of entries.
		 *
		 * @return Current number of entries.
		 */
		inline size_t size() const noexcept { return count_; }

		/**
		 * @brief True if size() == 0.
		 *
		 * @return True if size() == 0.
		 */
		inline bool empty() const noexcept { return count_ == 0; }

		/**
		 * @brief Removes key if present.
		 *
		 * Tombstone only: clears the entry's terminal marker in place but
		 * leaves the tree's subkeys/branches structurally untouched, so it
		 * doesn't reclaim the compression a full structural merge would -- a
		 * deliberate tradeoff (real node-merging is a separate, harder
		 * feature), not an oversight.
		 *
		 * @param key Key to remove.
		 * @return 1 if key was removed, 0 if key wasn't found.
		 */
		inline size_t erase(const Key& key) noexcept {
			RadixSetNode* node = locate(key);
			if(node == nullptr)
				return 0;
			node->terminal = false;
			--count_;
			return 1;
		}

		/**
		 * @brief Prints the tree's internal node structure to stdout, for
		 * debugging.
		 */
		inline void dump() const noexcept {
			if(root)
				root->dump();
		}

		/**
		 * @brief Prints each node's subkey length to stdout, for studying the
		 * distribution of subkey space allocated in the tree.
		 */
		inline void dumpSubkeySizes() const noexcept {
			if(root)
				root->dumpSubkeySizes();
		}

#ifdef RADIXSET_ENABLE_INVARIANT_CHECKS
		// Test-only -- see the RADIXSET_ENABLE_INVARIANT_CHECKS comment near
		// the top of this file for what this checks and why it's gated
		// behind its own macro rather than NDEBUG/ensure()'s usual gate.
		// Not documented via Doxygen: with the macro undefined (the normal
		// state for generating public docs), this member doesn't exist.
		inline void checkInvariants() const noexcept {
			if(root)
				root->checkInvariants();
		}
#endif

		/**
		 * @brief Forward iterator over a RadixSet's entries in ascending key
		 * order.
		 *
		 * Accessed via RadixSet::iterator / RadixSet::const_iterator (the same
		 * type -- see RadixSet's class documentation for why); not named
		 * directly. The tree stores no actual `Key` objects -- only path bytes
		 * -- so dereferencing reconstructs Key on the fly via
		 * `RadixSetKeyTraits<Key>::decode()` as the iterator walks, returning
		 * it by value.
		 *
		 * Forward-only: the underlying tree has no parent pointers, so there's
		 * no cheap way to go backwards.
		 */
		class Iterator {
			public:
				/// @cond INTERNAL
				// Return type of operator->(); users never name this directly --
				// it only exists so `it->...` has something to take the address
				// of, since operator*() has nothing real to point to (Key is
				// reconstructed fresh on each dereference, not stored).
				struct ArrowProxy {
					Key key;
					const Key* operator->() const noexcept { return &key; }
				};
				/// @endcond

				/// Standard iterator trait: this is a forward iterator (single-pass reset via multiple copies, no `operator--`).
				using iterator_category = std::forward_iterator_tag;
				/// Standard iterator trait: the type produced by dereferencing.
				using value_type = Key;
				/// Standard iterator trait: type used to express distance between iterators.
				using difference_type = std::ptrdiff_t;

				/**
				 * @brief Constructs an end() iterator.
				 */
				Iterator() noexcept = default;

				/**
				 * @brief Dereferences to the current key.
				 *
				 * @return The current Key, decoded fresh from the tree's path bytes.
				 */
				Key operator*() const noexcept {
					return RadixSetKeyTraits<Key>::decode(pathBytes.data(), pathBytes.size());
				}

				/**
				 * @brief Arrow access to the current key, e.g. `it->size()`.
				 *
				 * @return A proxy through which `->` reaches the current Key; see
				 * ArrowProxy's documentation for why this isn't just a plain
				 * pointer.
				 */
				ArrowProxy operator->() const noexcept {
					return ArrowProxy{**this};
				}

				/**
				 * @brief Advances to the next entry in ascending key order.
				 *
				 * @return `*this`, now referring to the next entry (or end()).
				 */
				Iterator& operator++() noexcept {
					current = stepToNextValue();
					return *this;
				}

				/**
				 * @brief Postfix increment.
				 *
				 * @return A copy of `*this` as it was before advancing.
				 */
				Iterator operator++(int) noexcept {
					Iterator copy = *this;
					++(*this);
					return copy;
				}

				/**
				 * @brief True if both iterators refer to the same entry, or both
				 * are end().
				 */
				friend bool operator==(const Iterator& a, const Iterator& b) noexcept {
					return a.current == b.current;
				}

				/**
				 * @brief Negation of operator==.
				 */
				friend bool operator!=(const Iterator& a, const Iterator& b) noexcept {
					return !(a == b);
				}

			private:
				friend class RadixSet;

				struct Frame {
					RadixSetNode* node;
					int nextStep; // -1 = haven't checked node's own terminal flag yet; 0.. = next branch index to try
					size_t depth; // pathBytes.size() before node's subkey was appended; restored on backtrack
				};

				// Traversal-state container selection. When Key encodes to a fixed
				// number of bytes (any arithmetic key -> RadixSetByteBuffer<N>, so
				// kEncodedBound > 0), both the stack depth and the reconstructed-key
				// buffer have a provable compile-time bound, so they live in a
				// heap-free BoundedVector and the whole iterator allocates nothing.
				// Variable-length encodings (std::string -> RadixSetByteView,
				// kEncodedBound == 0) and builds without BoundedVector.hpp fall back
				// to std::vector.
				static constexpr size_t kEncodedBound =
					RadixSetEncodedCapacity<typename RadixSetKeyTraits<Key>::Encoded>::value;
				static constexpr bool kUseBounded = RADIXSET_HAVE_BOUNDED_VECTOR && (kEncodedBound > 0);
#if RADIXSET_HAVE_BOUNDED_VECTOR
				// pathBytes holds at most the whole key (kEncodedBound bytes); the
				// stack holds at most one frame per node on a root-to-leaf path,
				// bounded by kEncodedBound + 1 (every descent consumes >= 1 key byte
				// into the child's subkey, plus the root). The max(,1) keeps the
				// capacities valid (nonzero) for the unselected BoundedVector type
				// when kUseBounded is false.
				static constexpr short kPathCap = static_cast<short>(kUseBounded ? kEncodedBound : 1);
				static constexpr short kStackCap = static_cast<short>(kUseBounded ? kEncodedBound + 1 : 1);
				using StackContainer = std::conditional_t<kUseBounded, BoundedVector<Frame, kStackCap>, std::vector<Frame>>;
				using PathContainer = std::conditional_t<kUseBounded, BoundedVector<unsigned char, kPathCap>, std::vector<unsigned char>>;
#else
				using StackContainer = std::vector<Frame>;
				using PathContainer = std::vector<unsigned char>;
#endif

				// Pushes node onto the traversal stack, extending pathBytes with its
				// subkey. Used both for the initial descent from root and for
				// descending into a branch. (A push_back loop rather than a range
				// insert() so it works identically for BoundedVector, which offers
				// no range insert; subkeys are short so this isn't a hot-path cost.)
				void pushNode(RadixSetNode* node) noexcept {
					size_t depthBefore = pathBytes.size();
					for(size_t i = 0; i < node->subkeyLength; ++i)
						pathBytes.push_back(node->subkey[i]);
					stack.push_back(Frame{node, -1, depthBefore});
				}

				// Advances the cursor to the next terminal node, in ascending key
				// order (pre-order over the tree: a node's own membership -- if any
				// -- sorts before all of its branches, and branch index order
				// already matches ascending byte order per RadixSetNode's own
				// mask/shift scheme). Returns nullptr once the traversal is
				// exhausted -- or, for a prefix_range() iterator, once it has
				// backtracked out of the prefix subtree entirely (see `floor`'s doc
				// comment below).
				RadixSetNode* stepToNextValue() noexcept {
					// static_cast: BoundedVector::size() returns short (its
					// capacities are always small), std::vector::size() returns
					// size_t -- match floor's type (size_t) rather than floor's,
					// since a stack this deep would already have overflowed a
					// short-capacitied BoundedVector long before this compare.
					while(static_cast<size_t>(stack.size()) >= floor) {
						Frame &top = stack.back();
						if(top.nextStep == -1) {
							top.nextStep = 0;
							if(top.node->terminal)
								return top.node;
							continue;
						}

						bool descended = false;
						while(top.nextStep < top.node->branchSpace) {
							int index = top.nextStep++;
							RadixSetNode* child = top.node->branches[index];
							if(child != nullptr) {
								pushNode(child); // invalidates `top` -- don't touch it again this iteration
								descended = true;
								break;
							}
						}
						if(descended)
							continue;

						// Cast keeps both container types happy: BoundedVector::resize
						// takes short, std::vector::resize takes size_t; top.depth
						// (<= kEncodedBound in the bounded case) fits either.
						pathBytes.resize(static_cast<decltype(pathBytes.size())>(top.depth));
						stack.pop_back();
					}
					return nullptr;
				}

				// Lower bound (inclusive) on stack.size() below which
				// stepToNextValue() must stop rather than backtrack further.
				// Every ordinary iterator (begin()/find()/lower_bound()/
				// upper_bound()) leaves this at its default, 1 -- and
				// `stack.size() >= 1` is exactly `!stack.empty()` for an
				// unsigned size, so their behavior is unchanged. prefix_range()
				// is the only caller that raises it: once the prefix node
				// itself has been popped back off the stack, everything left
				// belongs to an ancestor's unrelated sibling, not the prefix's
				// own subtree, so backtracking must stop there instead of
				// continuing to end().
				size_t floor = 1;

				StackContainer stack;
				PathContainer pathBytes;
				RadixSetNode* current = nullptr;
		};

		/**
		 * @brief Range returned by prefix_range() -- every entry whose key
		 * starts with a given prefix, in ascending order.
		 *
		 * A minimal begin()/end() wrapper around Iterator so
		 * `for(auto&& key : set.prefix_range(prefix))` reads naturally; not
		 * intended to be named directly (returned by prefix_range() via
		 * `auto`). Its end() is a plain default-constructed Iterator -- the
		 * same end() sentinel used everywhere else in this class -- because
		 * Iterator's own `floor` (see its doc comment) already makes begin()'s
		 * iterator stop there on its own once incremented past the last entry
		 * in the prefix's subtree.
		 */
		class PrefixRange final {
			public:
				/// @brief Iterator to the first entry with the queried prefix, or end() if none.
				inline Iterator begin() const noexcept { return first; }

				/// @brief Iterator one past the last entry with the queried prefix.
				inline Iterator end() const noexcept { return Iterator{}; }

			private:
				friend class RadixSet;
				Iterator first;
		};

		/// Iterator type; `iterator` and `const_iterator` are the same type -- see RadixSet's class documentation.
		using iterator = Iterator;
		/// Same as `iterator` -- see RadixSet's class documentation.
		using const_iterator = Iterator;

		/**
		 * @brief Iterator to the first entry in ascending key order, or end()
		 * if empty.
		 *
		 * @return Iterator to the first entry, or end().
		 */
		inline iterator begin() const noexcept { return beginImpl(); }

		/**
		 * @brief Iterator one past the last entry.
		 *
		 * @return end() iterator.
		 */
		inline iterator end() const noexcept { return Iterator{}; }

		/**
		 * @brief Same as begin() -- provided for std::set-like symmetry with
		 * cend(), since `iterator`/`const_iterator` are already the same type.
		 *
		 * @return Iterator to the first entry, or cend().
		 */
		inline const_iterator cbegin() const noexcept { return beginImpl(); }

		/**
		 * @brief Same as end() -- see cbegin().
		 *
		 * @return end() iterator.
		 */
		inline const_iterator cend() const noexcept { return Iterator{}; }

		/**
		 * @brief Finds key, returning an iterator to it.
		 *
		 * Incrementing the returned iterator continues in ascending key order,
		 * the same as a begin()-driven traversal that had stepped its way
		 * there.
		 *
		 * @param key Key to look up.
		 * @return Iterator to key's entry, or end() if key was never inserted.
		 */
		inline iterator find(const Key& key) const noexcept { return findImpl(key); }

		/**
		 * @brief Iterator to the first entry with key `>= key`, in ascending
		 * order -- matching `std::set::lower_bound()`.
		 *
		 * Unlike scanning forward from begin(), this is a single descent
		 * guided by the tree's own subkey/branch structure (cost bounded by
		 * key length x branch fan-out, not entry count).
		 *
		 * @param key Key to search for.
		 * @return Iterator to the first entry `>= key`, or end() if none.
		 */
		inline iterator lower_bound(const Key& key) const noexcept { return boundImpl<false>(key); }

		/**
		 * @brief Iterator to the first entry with key `> key`, in ascending
		 * order -- matching `std::set::upper_bound()`.
		 *
		 * Same descent as lower_bound(), differing only in that an exact
		 * match is skipped rather than returned.
		 *
		 * @param key Key to search for.
		 * @return Iterator to the first entry `> key`, or end() if none.
		 */
		inline iterator upper_bound(const Key& key) const noexcept { return boundImpl<true>(key); }

		/**
		 * @brief Returns a range over every entry whose key starts with
		 * `prefix`, in ascending order.
		 *
		 * A single top-down descent (cost bounded by `prefix`'s length x
		 * branch fan-out, not entry count) locates the node that roots every
		 * matching entry, then the returned range walks that subtree only --
		 * not the rest of the tree. `std::set` has no equivalent: faking this
		 * with `lower_bound`/`upper_bound` there needs a hand-constructed
		 * upper bound (e.g. incrementing `prefix`'s last byte), which has no
		 * valid answer when `prefix` ends in `0xFF`.
		 *
		 * A prefix only has meaning for a `Key` type where a shorter value is
		 * itself a valid `Key` -- true for `std::string` (this method's
		 * primary use case), not for a fixed-width type like `double` (there's
		 * no way to express "the leading 3 bytes of a double" as a `Key`). For
		 * those, `prefix_range(x)` still compiles and runs, but degenerates to
		 * at most a single entry, same as `find(x)`.
		 *
		 * @param prefix Prefix to search for.
		 * @return Range over every entry starting with `prefix`, empty if none
		 * match.
		 */
		inline PrefixRange prefix_range(const Key& prefix) const noexcept { return prefixRangeImpl(prefix); }

	private:
		// Shared by contains()/erase(), which just need a node pointer, not a
		// full resumable iterator.
		inline RadixSetNode* locate(const Key& key) const noexcept {
			if(root == nullptr)
				return nullptr;
			auto encoded = RadixSetKeyTraits<Key>::encode(key);
			return root->locate(encoded.data(), encoded.size());
		}

		Iterator beginImpl() const noexcept {
			Iterator it;
			if(root) {
				it.pushNode(root.get());
				it.current = it.stepToNextValue();
			}
			return it;
		}

		// Walks from root towards key, building the same traversal stack begin()
		// would have left behind had it stepped its way to this exact node --
		// so that incrementing the returned iterator resumes correctly.
		Iterator findImpl(const Key& key) const noexcept {
			if(root == nullptr)
				return Iterator{};

			auto encoded = RadixSetKeyTraits<Key>::encode(key);
			const unsigned char* ks = encoded.data();
			size_t keyLength = encoded.size();

			Iterator it;
			RadixSetNode* n = root.get();
			it.pushNode(n);

			while(true) {
				size_t subkeyLen = n->subkeyLength;
				if(subkeyLen > keyLength || memcmp(n->subkey, ks, subkeyLen) != 0)
					return Iterator{};

				ks += subkeyLen;
				keyLength -= subkeyLen;
				it.stack.back().nextStep = 0;

				if(keyLength == 0) {
					if(!n->terminal)
						return Iterator{};
					it.current = n;
					return it;
				}

				if(n->branchCount == 0)
					return Iterator{};

				int index = (*ks & n->mask) >> n->shift;
				RadixSetNode* child = n->branches[index];
				if(!child)
					return Iterator{};

				it.stack.back().nextStep = index + 1;
				n = child;
				it.pushNode(n);
			}
		}

		// Shared by lower_bound()/upper_bound(). A single top-down descent: at
		// each node, compares the node's subkey against the corresponding
		// slice of the target key. Whenever the comparison establishes that
		// an entire subtree sorts before or after the target, it stops
		// descending and sets the just-pushed Frame::nextStep so that
		// stepToNextValue() -- the same backtracking walk begin()/operator++
		// already use -- lands on the correct answer (either "first entry in
		// this subtree" or "backtrack to the next sibling"). This keeps cost
		// bounded by key length x branch fan-out rather than entry count.
		//
		// ExcludeEqual selects upper_bound's "> key" semantics over
		// lower_bound's ">= key" by skipping a node's own membership when the
		// descent lands on an exact match.
		template<bool ExcludeEqual>
		Iterator boundImpl(const Key& key) const noexcept {
			if(root == nullptr)
				return Iterator{};

			auto encoded = RadixSetKeyTraits<Key>::encode(key);
			const unsigned char* ks = encoded.data();
			size_t keyLength = encoded.size();

			Iterator it;
			RadixSetNode* n = root.get();
			it.pushNode(n);

			while(true) {
				size_t subkeyLen = n->subkeyLength;
				size_t common = std::min(subkeyLen, keyLength);
				int cmp = common == 0 ? 0 : memcmp(n->subkey, ks, common);

				if(cmp < 0) {
					// This node's subkey -- and so its whole subtree, membership
					// included -- sorts before key. Skip both entirely so
					// stepToNextValue() backtracks to the next sibling.
					it.stack.back().nextStep = n->branchSpace;
					break;
				}
				if(cmp > 0) {
					// This node's subkey -- and so its whole subtree -- sorts
					// after key. The first entry in this subtree is the
					// answer; nextStep is still -1 from pushNode(), so
					// stepToNextValue() checks this node's own membership first.
					break;
				}

				// cmp == 0: matched over the common length.
				if(subkeyLen >= keyLength) {
					// key is fully consumed by this node's own subkey. If
					// they're the same length, this node IS the exact match;
					// upper_bound must skip its membership and move on to
					// whatever comes after it (which, sharing this exact key
					// as a prefix, is still necessarily > key).
					if(subkeyLen == keyLength && ExcludeEqual)
						it.stack.back().nextStep = 0;
					break;
				}

				// More key bytes remain -- this node's own membership (if any)
				// corresponds to a strictly shorter, and so lesser, key.
				ks += subkeyLen;
				keyLength -= subkeyLen;
				unsigned char nextByte = *ks;

				// Scan for the smallest-indexed branch whose first byte is
				// >= nextByte -- branchSpace is a small constant, not n, and
				// this avoids relying on mask/shift arithmetic (only proven
				// accurate for bytes that have actually been inserted) to
				// place a byte that may never have been seen before.
				RadixSetNode* next = nullptr;
				int landedIndex = 0;
				for(int i = 0; i < n->branchSpace; ++i) {
					RadixSetNode* branch = n->branches[i];
					if(!branch || branch->subkey[0] < nextByte)
						continue;
					next = branch;
					landedIndex = i;
					break;
				}

				if(!next) {
					// No branch reaches far enough -- backtrack.
					it.stack.back().nextStep = n->branchSpace;
					break;
				}

				it.stack.back().nextStep = landedIndex + 1;
				n = next;
				it.pushNode(n);
				if(next->subkey[0] != nextByte)
					break; // Landed on the next-greater sibling; its subtree-min is the answer.
				// Exact-byte continuation -- loop to compare the rest of the key.
			}

			it.current = it.stepToNextValue();
			return it;
		}

		// Shared by prefix_range(). Descends toward the node whose accumulated
		// subkey exactly finishes consuming prefix's encoded bytes -- the node
		// that roots every entry starting with prefix -- then returns a range
		// over that subtree. Structurally the same mask/shift descent
		// findImpl() uses above (a branch picked by mask/shift is only trusted
		// once the *next* loop iteration's memcmp confirms it, exactly as
		// findImpl() relies on), but the stopping condition differs: findImpl
		// requires the whole key to be consumed AND membership at that exact
		// node; this stops as soon as prefix itself is consumed, member or
		// not, since a prefix's own node is frequently a structural
		// branch-point with no membership of its own (e.g. "appl" over
		// "apple"/"apply").
		PrefixRange prefixRangeImpl(const Key& prefix) const noexcept {
			if(root == nullptr)
				return PrefixRange{};

			auto encoded = RadixSetKeyTraits<Key>::encode(prefix);
			const unsigned char* ks = encoded.data();
			size_t remaining = encoded.size();

			Iterator it;
			RadixSetNode* n = root.get();
			it.pushNode(n);

			while(true) {
				size_t subkeyLen = n->subkeyLength;
				size_t common = std::min(subkeyLen, remaining);
				if(memcmp(n->subkey, ks, common) != 0)
					return PrefixRange{};

				if(remaining <= subkeyLen) {
					// prefix is fully consumed by this node's own subkey -- this
					// node roots every matching entry. nextStep is still -1 from
					// pushNode(), so stepToNextValue() checks this node's own
					// membership first, same as a begin()-driven traversal
					// starting here would. floor pins backtracking to this
					// node's depth, so the walk stops the moment it would leave
					// this subtree.
					it.floor = it.stack.size();
					it.current = it.stepToNextValue();
					PrefixRange range;
					range.first = it;
					return range;
				}

				ks += subkeyLen;
				remaining -= subkeyLen;

				if(n->branchCount == 0)
					return PrefixRange{};

				int index = (*ks & n->mask) >> n->shift;
				RadixSetNode* child = n->branches[index];
				if(!child)
					return PrefixRange{};

				it.stack.back().nextStep = index + 1;
				n = child;
				it.pushNode(n);
			}
		}

		// Declared before root so that on destruction root (the unique_ptr) is
		// torn down first -- running ~RadixSetNode over the whole tree to free
		// branch arrays -- while the arena's memory is still alive, and only
		// then is arena_ destroyed to release the blocks. (Members destruct in
		// reverse declaration order.)
		RadixSetArena arena_;
		std::unique_ptr<RadixSetNode> root;
		size_t count_ = 0;
};

/// @cond INTERNAL

// --- RadixSetNode implementation -------------------------------------------

// Lookup tables for shift, mask, and branchSpace, keyed by the "relevant bits"
// (the XOR of every sibling branch's first byte). One instance per process,
// regardless of how many translation units include this header.
class RadixSetAttributeTables final {
public:
	RadixSetAttributeTables() {
		for(int relevantBits = 1; relevantBits < 256; relevantBits++) {
			// Figure out the highest bit we are interested in
			int highestSetBit = 7;
			int bitMask = 1 << highestSetBit;
			while(!(relevantBits & bitMask)) {
				bitMask >>= 1;
				highestSetBit--;
			}

			// Figure out the lowest bit we are interested in
			int lowestSetBit = 0;
			bitMask = 1;
			while(!(relevantBits & bitMask)) {
				lowestSetBit++;
				bitMask <<= 1;
			}

			// Set all the bits between the lowestSetBit and the highestSetBit
			// This can then be our mask. (If we don't set all the bits, the
			// mask will effectively filter out some branches even though we have
			// allocated memory for them.)
			bitMask <<= 1;
			int relevantRange = relevantBits;
			for(int bit = lowestSetBit + 1; bit < highestSetBit; ++bit, bitMask <<= 1)
				relevantRange |= bitMask;
			mask[relevantBits] = relevantRange;

			// If we wanted to minimize space usage, we could try increasing
			// amounts of shift with the hopes that we could drop a few bits.
			// (...each bit dropping memory requirements in half.)
			// However, that would take time, and there's a good chance we
			// might just have to add the bits back in later (since we
			// already know there is variation in them), so let's just
			// use all of them. Here we are trading memory for performance.
			// (and I don't have to write a bunch of obscure code)
			branchSpace[relevantBits] = 2 << (highestSetBit - lowestSetBit);
			shift[relevantBits] = lowestSetBit;
		}
	}

	int getShift(int relevantBits) { return(shift[relevantBits]); }
	int getMask(int relevantBits) { return(mask[relevantBits]); }
	int getBranchSpace(int relevantBits) { return(branchSpace[relevantBits]); }

private:
	int shift[256];
	int mask[256];
	int branchSpace[256];
};

inline RadixSetAttributeTables& radixSetAttributeTables() {
	static RadixSetAttributeTables tables;
	return tables;
}

// Constructor for RadixSetNode with an initial key. Only ever invoked by
// create() (placement new into arena memory); subkey storage past the first
// byte is the flexible-array tail create() sized the allocation for.
inline RadixSetNode::RadixSetNode(const unsigned char* key, const size_t length) noexcept {
	memcpy(subkey, key, length);
	subkeyLength = length;
	branchCount = branchSpace = shift = mask = 0;
}

// Destructor: recurses to tear down the subtree, freeing branch arrays (which
// stay on calloc/free). It does NOT free node *memory* -- that belongs to the
// arena (see operator delete) and is released wholesale when the owning
// RadixSet's arena is destroyed/reset. The recursion still happens because
// RadixSet's unique_ptr root does `delete root`, which runs this on every
// node (each node's no-op operator delete then leaves its bytes to the
// arena).
inline RadixSetNode::~RadixSetNode() {
	if(branches) {
		for(int i = 0; i < branchSpace; ++i)
			if(branches[i])
				delete branches[i];
	}
	free(branches);
}

// Returns a deep copy of this node and its entire subtree, allocated from
// arena via the same factories the insert path uses. (Branch arrays still use
// calloc, matching expandBranches().)
inline RadixSetNode* RadixSetNode::clone(RadixSetArena& arena) const {
	RadixSetNode* copy = terminal
		? createLeaf(arena, subkey, subkeyLength)
		: create(arena, subkey, subkeyLength);

	copy->branchCount = branchCount;
	copy->branchSpace = branchSpace;
	copy->shift = shift;
	copy->mask = mask;
	copy->referenceByte = referenceByte;

	if(branchSpace > 0) {
		copy->branches = static_cast<RadixSetNode**>(calloc(sizeof(RadixSetNode*), branchSpace));
		for(int i = 0; i < branchSpace; ++i)
			if(branches[i] != nullptr)
				copy->branches[i] = branches[i]->clone(arena);
	}

	return copy;
}

// Protected insert() method does the real work of inserting a new key
inline bool RadixSetNode::insert(RadixSetArena& arena, const unsigned char *key, const int keyLength) noexcept {
	RadixSetNode* n = const_cast<RadixSetNode*>(this);
	const unsigned char *keyPosition = key;
	const unsigned char *subkeyPosition = subkey;
	int subkeyIndex = 0;
	int keyIndex = 0;
	int subkeyLength = static_cast<int>(this->subkeyLength);

tryNextNode:
	while(subkeyIndex < subkeyLength && keyIndex < keyLength && subkeyPosition[subkeyIndex] == keyPosition[keyIndex]) {
		++subkeyIndex;
		++keyIndex;
	}

	if(subkeyIndex < subkeyLength) {
		// Our subkey and key differ in the middle, so we need to split this node vertically.
		// A diverging subkey means this exact key was never stored at this node before.
		n->splitNode(arena, subkeyPosition, subkeyIndex, keyPosition, keyIndex, keyLength);
		return true;
	} else if(keyIndex < keyLength) {
		// Go to branch node
		if(n->branchCount == 0) {
			// We don't currently have any branches
			// We need to break this node into 2 with a parent / child relationship
			RadixSetNode* newNode = createLeaf(arena, keyPosition + keyIndex, keyLength - keyIndex);

			// Create a single branch
			n->branchCount = 1;
			n->branchSpace = 1;
			n->referenceByte = keyPosition[keyIndex];

			// Add our branch. Nothing to delete since count used to be 0
			n->branches = static_cast<RadixSetNode**>(calloc(sizeof(RadixSetNode*), 1));
			n->branches[0] = newNode;
			return true;
		} else {
			// We have branches, so see if the one we need exists
			int index = (keyPosition[keyIndex] & n->mask) >> n->shift;
			RadixSetNode *childNode = n->branches[index];
			if(!childNode) {
				// The slot is empty. Claiming it directly is only safe if
				// this key's bits *outside* the mask agree with the existing
				// children's -- every existing child is guaranteed to agree
				// there (that's what "relevant bits" means: exactly the bits
				// the mask was derived to ignore), so referenceByte (an
				// arbitrary existing child's byte, kept in sync at every
				// branch-creation site below) stands in for all of them
				// without needing to scan branches[] for one. If this key's
				// outside-mask bits differ, its true sort position relative
				// to the existing children isn't determined by index alone
				// (indices only compare the in-mask bits), so landing in an
				// empty slot doesn't mean it landed in the right one. A
				// colliding key at a different index would eventually
				// trigger expandBranches and fix this, but nothing forces
				// that to happen -- an outlier byte is only safe to place
				// directly once the current mask already reaches its
				// distinguishing bit(s), so force that recompute now
				// instead of leaving the branch array out of order.
				unsigned char outsideMask = static_cast<unsigned char>(~n->mask);
				if((n->referenceByte & outsideMask) == (keyPosition[keyIndex] & outsideMask)) {
					n->branches[index] = createLeaf(arena, keyPosition + keyIndex, keyLength - keyIndex);
					// expandBranches() bumps branchCount itself when it adds a
					// branch via the collision path below; this direct-claim
					// path must do the same so branchCount stays an accurate
					// count of populated slots (checkInvariants() relies on
					// this, and it's otherwise misleadingly cheap to get wrong
					// since branchCount is only ever compared against 0
					// elsewhere in this file, which stays correct either way).
					++n->branchCount;
				} else {
					n->expandBranches(arena, keyPosition + keyIndex, keyLength - keyIndex);
				}
				return true;
			} else if(*childNode->subkey != keyPosition[keyIndex]) {
				// Expand the range of the keys
				n->expandBranches(arena, keyPosition + keyIndex, keyLength - keyIndex);
				return true;
			} else {
				// Move to the branch and repeat.
				n = childNode;
				subkeyPosition = n->subkey;
				subkeyLength = static_cast<int>(n->subkeyLength);
				subkeyIndex = 0;

				// Note: I don't usually use gotos, but this is an exceptional circumstance.
				// The code actually wound up looking a lot cleaner this way, and is more performant.
				goto tryNextNode;
			}
		}
	} else {
		// Perfect key match -- we belong in this node
		bool wasNew = !n->terminal;
		n->terminal = true;
		return wasNew;
	}
}

// Called when a node needs to split vertically (i.e. the subkey is getting split)
inline void RadixSetNode::splitNode(RadixSetArena& arena, const unsigned char *ss, const int subkeyIndex, const unsigned char *ks, const int keyIndex, const int keyLength) noexcept {
	// Create a new child that contains most of our current info, minus some of
	// the subkey. It inherits our old terminal marker as-is.
	RadixSetNode* newChild1 = create(arena, ss + subkeyIndex, subkeyLength - subkeyIndex);
	newChild1->branchCount = branchCount;
	newChild1->branchSpace = branchSpace;
	newChild1->shift = shift;
	newChild1->mask = mask;
	newChild1->referenceByte = referenceByte;
	newChild1->branches = branches;
	newChild1->terminal = this->terminal;

	// Break the subkey apart
	subkeyLength = subkeyIndex;

	if(keyIndex < keyLength) {
		// The subkey and key differ somewhere in the middle
		// We need to break this subkey apart, and make two children
		RadixSetNode *newChild2 = createLeaf(arena, ks + keyIndex, keyLength - keyIndex);

		branchCount = 2;
		branchSpace = 2;
		this->terminal = false;

		// Figure out which bit we are going to use as the hash value
		shift = 7;
		mask = 0x80;
		int hash1 = newChild1->subkey[0];
		int hash2 = newChild2->subkey[0];
		while((hash1 & mask) >> shift == (hash2 & mask) >> shift) {
			shift--;
			mask >>= 1;
		}
		referenceByte = static_cast<unsigned char>(hash1);

		// Re-initialize branches, since we transferred ours to our new child
		branches = static_cast<RadixSetNode**>(calloc(sizeof(RadixSetNode*), 2));
		branches[(hash1 & mask) >> shift] = newChild1;
		branches[(hash2 & mask) >> shift] = newChild2;
	} else {
		// Our subkey is bigger than the provided key.
		// We need to break this node into 2 with a parent / child relationship
		branchCount = 1;
		branchSpace = 1;

		// There is only one branch
		shift = 0;
		mask = 0;
		referenceByte = newChild1->subkey[0];

		// Re-initialize branches, since we transferred ours to our new child
		branches = static_cast<RadixSetNode**>(calloc(sizeof(RadixSetNode*), 1));
		branches[0] = newChild1;

		// Child already has our old terminal marker, so just mark this node
		// terminal too (no reallocation needed, unlike the map case's value
		// storage).
		this->terminal = true;
	}
}

// Called when an existing RadixSetNode needs more branches to accommodate a new child
inline void RadixSetNode::expandBranches(RadixSetArena& arena, const unsigned char *key, const int keyLength) noexcept {
	// Compute the logical and + logical or of all the hash values
	int ands = key[0];
	int ors = ands;
	std::for_each(branches, branches + branchSpace, [&ands, &ors](RadixSetNode* &branch){
		if(branch != nullptr) {
			int branchHash = branch->subkey[0];
			ors |= branchHash;
			ands &= branchHash;
		}
	});

	// This will have all the bits we are interested in set
	int relevantBits = (~ands) & ors;

	RadixSetAttributeTables &tables = radixSetAttributeTables();
	shift = tables.getShift(relevantBits);
	mask = tables.getMask(relevantBits);

	int oldBranchSpace = branchSpace;
	branchSpace = tables.getBranchSpace(relevantBits);
	branchCount++;
	referenceByte = key[0];

	// Rehash the branches
	RadixSetNode **newBranches = static_cast<RadixSetNode**>(calloc(sizeof(RadixSetNode*), branchSpace));
	std::for_each(branches, branches + oldBranchSpace, [this, newBranches](RadixSetNode* &branch) {
		if(branch != nullptr) {
			int branchHash = branch->subkey[0];
			int newBranchIndex = (branchHash & mask) >> shift;
			newBranches[newBranchIndex] = branch;
		}
	});
	free(branches);
	branches = newBranches;

	// Lastly, add our new branch that we just made room for
	int newBranchIndex = (key[0] & mask) >> shift;
	ensure(branches[newBranchIndex] == nullptr, "expandBranches: branch slot already occupied");
	branches[newBranchIndex] = createLeaf(arena, key, keyLength);
}

// Locates a key and returns the node holding it, or nullptr if the key was
// never inserted. Only terminal nodes represent a key that was actually
// inserted -- a structural match against a non-terminal branch-only node's
// subkey (i.e. a prefix shared by more than one inserted key, but never
// itself inserted) must not count as found.
inline RadixSetNode* RadixSetNode::locate(const unsigned char* ks, size_t keyLength) noexcept {
	RadixSetNode* n = this;
	const unsigned char *ss = subkey;

	size_t subkeyLength = n->subkeyLength;
	while(subkeyLength <= keyLength) {
		if(memcmp(ss, ks, subkeyLength))
			return nullptr;

		// Advance the section of the key we are considering
		ks += subkeyLength;
		keyLength -= subkeyLength;
		if(keyLength == 0)
			return n->terminal ? n : nullptr;

		// We expect more in a branch
		if(n->branchCount == 0)
			return nullptr;

		int index = (*ks & n->mask) >> n->shift;
		n = n->branches[index];
		if(!n)
			return nullptr;

		ss = n->subkey;
		subkeyLength = n->subkeyLength;
	}

	return nullptr;
}

// Dumps out the tree contents for debugging purposes
inline void RadixSetNode::dump() const noexcept {
	std::cout << "RadixSetNode " << std::hex << this << std::endl;
	std::cout << " subkey " << subkey << std::endl;
	std::cout << " branchCount " << std::dec << branchCount << std::endl;
	std::cout << " branchSpace " << std::dec << branchSpace << std::endl;
	std::cout << " mask " << std::hex << static_cast<int>(mask) << std::endl;
	std::cout << " shift " << static_cast<int>(shift) << std::endl;
	for(int i = 0; i < branchSpace; ++i)
		if(branches[i] == nullptr)
			std::cout << " " << i << " branch " << "null" << std::endl;
		else
			std::cout << " " << i << " branch " << std::hex << branches[i]->subkey << std::endl;
	std::cout << std::endl;

	// Dump out the children recursively
	for(int i = 0; i < branchSpace; ++i)
		if(branches[i] != nullptr)
			branches[i]->dump();
}

// Dumps out subkey sizes -- useful for studying the allocation dynamics
inline void RadixSetNode::dumpSubkeySizes() const noexcept {
	std::cout << subkeyLength << std::endl;
	for(int i = 0; i < branchSpace; ++i)
		if(branches[i] != nullptr)
			branches[i]->dumpSubkeySizes();
}

#ifdef RADIXSET_ENABLE_INVARIANT_CHECKS
// Test-only (see the RADIXSET_ENABLE_INVARIANT_CHECKS comment near the top
// of this file). Recursively re-derives, for every populated branch, the
// properties the rest of this class's algorithms assume hold without
// re-checking: that the branch's own first byte hashes back to its own slot
// under this node's current mask/shift, that ascending branch index
// corresponds to ascending real byte value (the ordering guarantee the
// forward iterator, lower_bound(), and upper_bound() all depend on), and
// that referenceByte still agrees with every populated branch's bits outside
// the mask (the property insert()'s empty-slot fast path relies on to avoid
// scanning branches[] for a sibling). These are exactly the invariants a
// stale mask/shift/referenceByte can silently violate -- see the empty-slot
// fast path in insert().
inline void RadixSetNode::checkInvariants() const noexcept {
	// [[maybe_unused]]: ensure() (per Ensure.hpp) compiles to a no-op under
	// NDEBUG, including its arguments -- so in an NDEBUG build these locals,
	// which exist only to feed ensure()'s condition/message, would otherwise
	// be flagged unused (set-but-never-read) under -Werror.
	[[maybe_unused]] int populated = 0;
	[[maybe_unused]] unsigned char outsideMask = static_cast<unsigned char>(~mask);
	const RadixSetNode* previous = nullptr;
	for(int i = 0; i < branchSpace; ++i) {
		RadixSetNode* branch = branches[i];
		if(!branch)
			continue;
		++populated;

		[[maybe_unused]] int expectedIndex = (branch->subkey[0] & mask) >> shift;
		ensure(expectedIndex == i,
			"RadixSet invariant violated: branch at index {} (byte {:#04x}) hashes to index {} under this node's own mask {:#04x}/shift {}",
			i, branch->subkey[0], expectedIndex, static_cast<unsigned>(mask), static_cast<unsigned>(shift));

		// Only checked when branchCount < branchSpace (an empty slot
		// exists): that's the only state insert()'s empty-slot fast path
		// ever consults referenceByte in, and it's also the only state that
		// guarantees the property -- a node only ever reaches it via
		// expandBranches(), whose mask is derived from the AND/OR of every
		// current child's byte (so all of them provably agree outside it).
		// A node fresh out of splitNode()'s 1- or 2-child case is always
		// fully saturated (branchCount == branchSpace) and uses a cheaper
		// single-differing-bit mask that carries no such guarantee -- e.g.
		// two children whose bytes differ in more than one bit position
		// (0x11 vs 0x22: bit5 splits them, but they also disagree on bit0
		// vs bit1, both outside that single-bit mask) -- which is fine
		// because that node is saturated and the fast path can never fire
		// on it.
		if(branchCount < branchSpace)
			ensure((branch->subkey[0] & outsideMask) == (referenceByte & outsideMask),
				"RadixSet invariant violated: branch byte {:#04x}'s bits outside mask {:#04x} disagree with this node's referenceByte {:#04x}",
				branch->subkey[0], static_cast<unsigned>(mask), static_cast<unsigned>(referenceByte));

		if(previous != nullptr)
			ensure(previous->subkey[0] < branch->subkey[0],
				"RadixSet invariant violated: branch index order does not match ascending byte order ({:#04x} sorts before {:#04x} in the array but not by value)",
				previous->subkey[0], branch->subkey[0]);
		previous = branch;

		branch->checkInvariants();
	}
	ensure(populated == branchCount,
		"RadixSet invariant violated: branchCount ({}) does not match the number of populated branch slots ({})",
		branchCount, populated);
}
#endif

/// @endcond
