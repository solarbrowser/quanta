/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_ARRAY_BUFFER_H
#define QUANTA_ARRAY_BUFFER_H

#include "quanta/core/runtime/Object.h"
#include <span>
#include "quanta/core/runtime/Value.h"
#include <atomic>
#include <vector>
#include <memory>
#include <cstdint>

#ifdef _WIN32
    #include <malloc.h>
#else
    #include <cstdlib>
#endif

namespace Quanta {

class Context;

class TypedArrayBase;

class ArrayBuffer : public Object {
public:
    // Refcounted byte storage, decoupled from the GC-cell wrapper. A
    // SharedArrayBuffer's store is referenced by wrapper cells in several
    // agents at once (each agent's heap owns its own wrapper, threads never
    // share cells); byte_length is atomic so grow() in one agent is visible
    // in every other. Growable stores allocate max_byte_length up front and
    // zero it, so growing never moves or exposes stale bytes.
    struct BackingStore {
        uint8_t* data = nullptr;
        std::atomic<size_t> byte_length{0};
        size_t max_byte_length = 0;
        bool growable = false;
        // Memory the embedder owns: handed back through this when the last reference goes,
        // instead of being freed here.
        void (*external_release)(void* data, void* user) = nullptr;
        void* external_user = nullptr;
        // A small store comes from operator new (mimalloc), zeroed by hand, and goes back the same way.
        bool from_new = false;
        bool from_new_aligned = false;
        ~BackingStore();
    };

protected:
    // ArrayBuffer and SharedArrayBuffer share ObjectType::ArrayBuffer (no
    // separate tag), so this is the only way to tell them apart once
    // is_shared_array_buffer() is no longer virtual -- set true only by
    // SharedArrayBuffer's own constructors.
    bool is_shared_ = false;

private:
    friend struct JitTypedLayout;   // the optimizing tier reads a view's buffer in generated code
    std::shared_ptr<BackingStore> store_;
    bool is_detached_;
    bool is_immutable_ = false;
    bool is_resizable_;
    // The storage's bytes while the buffer is neither resizable nor detached and has them, null otherwise: what the optimizing tier checks a view's buffer
    // by, in one load, and reads it through (kept by the constructors and detach, the only places the three can change).
    uint8_t* fast_data_ = nullptr;
    void note_fast_data() { fast_data_ = (!is_resizable_ && !is_detached_ && store_) ? store_->data : nullptr; }

    std::vector<TypedArrayBase*> attached_views_;

    // Moves each time a buffer of this thread is detached: the optimizing tier's loops that call out keep a view's data from before the loop and check
    // only this, a patched no-op, where they read through it (Opt.inc's CheckEpoch kind 6).
    static constinit thread_local uint64_t detach_epoch_;

    static constexpr size_t DEFAULT_ALIGNMENT = 16;

public:
    static uint64_t detach_epoch() { return detach_epoch_; }
    static const uint64_t* detach_epoch_addr() { return &detach_epoch_; }
    explicit ArrayBuffer(size_t byte_length);
    explicit ArrayBuffer(size_t byte_length, size_t max_byte_length);
    ArrayBuffer(const uint8_t* source, size_t byte_length);
    explicit ArrayBuffer(std::shared_ptr<BackingStore> store);

    ~ArrayBuffer();

    size_t byte_length() const {
        return (is_detached_ || !store_) ? 0 : store_->byte_length.load(std::memory_order_seq_cst);
    }
    size_t max_byte_length() const { return store_ ? store_->max_byte_length : 0; }
    bool is_detached() const { return is_detached_; }
    bool is_resizable() const { return is_resizable_; }
    bool is_shared() const { return is_shared_; }

    // An immutable buffer's bytes never change after it is made. A module
    // imported for its bytes is the only thing that makes one.
    bool is_immutable() const { return is_immutable_; }
    void set_immutable(bool v) { is_immutable_ = v; }

    uint8_t* data() { return (is_detached_ || !store_) ? nullptr : store_->data; }
    const uint8_t* data() const { return (is_detached_ || !store_) ? nullptr : store_->data; }

    const std::shared_ptr<BackingStore>& backing_store() const { return store_; }
    
    bool read_bytes(size_t offset, void* dest, size_t count) const;
    bool write_bytes(size_t offset, const void* src, size_t count);
    
    std::unique_ptr<ArrayBuffer> slice(size_t start, size_t end = SIZE_MAX) const;
    bool resize(size_t new_byte_length);
    void detach();
    // Detaches the buffer and hands its storage over whole: what a transfer of the whole of a buffer that is nobody else's gives the new buffer, instead of a copy.
    std::shared_ptr<BackingStore> detach_taking_store() {
        std::shared_ptr<BackingStore> store = std::move(store_);
        detach();
        return store;
    }
    
    static std::unique_ptr<ArrayBuffer> allocate(size_t byte_length);
    static std::unique_ptr<ArrayBuffer> allocate_resizable(size_t byte_length, size_t max_byte_length);
    
    void register_view(TypedArrayBase* view);
    void unregister_view(TypedArrayBase* view);
    void detach_all_views();
    
    static Value constructor(Context& ctx, std::span<const Value> args, Value receiver);
    static Value prototype_slice(Context& ctx, std::span<const Value> args, Value receiver);
    static Value prototype_resize(Context& ctx, std::span<const Value> args, Value receiver);
    static Value get_byteLength(Context& ctx, std::span<const Value> args, Value receiver);
    static Value get_maxByteLength(Context& ctx, std::span<const Value> args, Value receiver);
    static Value get_resizable(Context& ctx, std::span<const Value> args, Value receiver);
    
    static Value isView(Context& ctx, std::span<const Value> args, Value receiver);
    
    // No longer virtual on Object -- see Object::get_property()'s own
    // switch-based dispatch in Object.cpp.
    Value get_property(const std::string& key) const;
    
    std::string to_string() const;
    void mark_references() const;

private:
    static std::shared_ptr<BackingStore> make_store(size_t byte_length,
                                                    size_t max_byte_length,
                                                    bool growable);
    static uint8_t* allocate_aligned(size_t size, size_t alignment = DEFAULT_ALIGNMENT);
    static void deallocate_aligned(uint8_t* ptr);
    bool check_bounds(size_t offset, size_t count) const;
    void initialize_properties();
};

/**
 * ArrayBuffer factory for creating instances
 */
namespace ArrayBufferFactory {
    std::unique_ptr<ArrayBuffer> create(size_t byte_length);
    std::unique_ptr<ArrayBuffer> create_resizable(size_t byte_length, size_t max_byte_length);
    std::unique_ptr<ArrayBuffer> from_data(const uint8_t* data, size_t byte_length);
    std::unique_ptr<ArrayBuffer> from_string(const std::string& str);
    std::unique_ptr<ArrayBuffer> from_vector(const std::vector<uint8_t>& vec);
}


class SharedArrayBuffer : public ArrayBuffer {
public:
    explicit SharedArrayBuffer(size_t byte_length);
    SharedArrayBuffer(size_t byte_length, size_t max_byte_length);
    // Wraps an existing store: how a second agent receives a SAB. The new
    // wrapper is a cell of the receiving agent's heap; only the store is shared.
    explicit SharedArrayBuffer(std::shared_ptr<BackingStore> store);

    // Monotonic: false when new_byte_length is below the current length
    // (spec: grow never shrinks), even if another agent grows concurrently.
    bool grow(size_t new_byte_length);
};

}

#endif
