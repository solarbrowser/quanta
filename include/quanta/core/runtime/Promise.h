/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/.
 */

#ifndef QUANTA_PROMISE_H
#define QUANTA_PROMISE_H

#include "quanta/core/runtime/Value.h"
#include <span>
#include "quanta/core/runtime/Object.h"
#include <memory>
#include <vector>

namespace Quanta {

class Context;
class Function;
class Engine;

enum class PromiseState {
    PENDING,
    FULFILLED,
    REJECTED
};


class Promise : public Object {
public:
    // ThenRecord tracks the handler pair AND the child promise for proper chaining
    struct ThenRecord {
        Function* on_fulfilled;
        Function* on_rejected;
        Promise* child;
    };

private:
    PromiseState state_;
    // [[PromiseIsHandled]]. Sits here to land in the padding the following
    // Value's alignment already leaves behind.
    bool is_handled_ = false;
    // Everything that can settle it reaches it by an edge the collector sees (resolve and reject of its constructor, or the
    // async function it is the result of): an async function that waits for it need not be a root.
    bool settlers_traced_ = false;
    Value value_;
    std::vector<ThenRecord> then_records_;
    Context* context_;
    Engine* engine_;

public:
    explicit Promise(Context* ctx = nullptr);

    void trace(Visitor& v);
    ~Promise();

    void fulfill(const Value& value);
    void reject(const Value& reason);
    
    // `child`, when given, is the promise the reaction settles (a native promise made by the caller) instead of a new one.
    Promise* then(Function* on_fulfilled, Function* on_rejected = nullptr, Promise* child = nullptr);
    Promise* catch_method(Function* on_rejected);
    Promise* finally_method(Function* on_finally);
    
    static Promise* resolve(const Value& value);
    static Promise* reject_static(const Value& reason);
    static Promise* all(const std::vector<Promise*>& promises);
    static Promise* race(const std::vector<Promise*>& promises);
    
    static Value withResolvers(Context& ctx, std::span<const Value> args, Value receiver);
    static Value try_method(Context& ctx, std::span<const Value> args, Value receiver);
    
    void mark_settlers_traced() { settlers_traced_ = true; }
    bool settlers_traced() const { return settlers_traced_; }
    PromiseState get_state() const { return state_; }
    // The context the promise was made in, and so the realm it belongs to.
    Context* creation_context() const { return context_; }
    const Value& get_value() const { return value_; }
    bool is_pending() const { return state_ == PromiseState::PENDING; }
    bool is_fulfilled() const { return state_ == PromiseState::FULFILLED; }
    bool is_rejected() const { return state_ == PromiseState::REJECTED; }
    
    static void setup_promise_methods(Promise* promise);

    // HostPromiseRejectionTracker. A promise rejected while nothing is watching
    // is recorded, and taken back off the list if a handler shows up later.
    // report_unhandled_rejections() drains what is left.
    static void report_unhandled_rejections();

    // How every await and every promise adoption consumes a settled promise.
    // Taking a rejection's reason IS handling it -- the reason is on its way to
    // being rethrown into the awaiting frame or passed to another promise -- so
    // this marks [[PromiseIsHandled]], which then() only does while the promise
    // is still pending.
    Value take_settled_value();

    // The promise has someone waiting on it that the engine does not know of (the host's): its rejection is
    // not reported as unhandled, and attaching a reaction later reports nothing either.
    void mark_handled();

private:
    void execute_handlers();
};

// get_type()-based replacement for dynamic_cast<Promise*> -- see as_function() in Object.h.
inline Promise* as_promise(Object* obj) {
    return (obj && obj->get_type() == Object::ObjectType::Promise) ? static_cast<Promise*>(obj) : nullptr;
}
inline const Promise* as_promise(const Object* obj) {
    return (obj && obj->get_type() == Object::ObjectType::Promise) ? static_cast<const Promise*>(obj) : nullptr;
}

}

#endif
