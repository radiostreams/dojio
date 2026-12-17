
# Dojio

## Best practices for Dojio usage


### Rule #1: Do *NOT* pass reference captures in the lambda associated with Dojio callbacks. Including 'this'

*Reason*: Asynchronous programming is notoriously tricky and it is extremly easy to create footguns with use-after-free and dangling references in callbacks.

*Solution*:
- Dojio is constructed around the idea of value semantics
- Do not even pass 'this' in the capture of a lambda, pass data element individually.
- You should be able to do everything you want with Dojio using only Move and Copy semantics
- If you need to pass complex value using Move semantics: 
  - Use the template `BoxPtr`

*Consequences if not respected*: You *will* shoot yourself in the foot and encounter memory issues

### Rule #2: Do not use std::shared_ptr to share value between callback

*Resons*: std::shared_ptr uses internally atomic inc/dec. This implies a performance penatly which is not required with Dojio

*Solution*: use `SharedValue`. It is a lighter and faster alternative.

*Consequences if not respected*: Performance penalty and useless allocations


### Rule #3: Do not use `Engines` methods from other thread than the processing one


*Reason*: Engine APIs, including submit are not thread safe and you will crash or trigger race conditions

*Solution*: 
- Use `MailBox` / `MultiMailBox` for communicating between threads or `Engine` instances with values inside or `std::variant` of values

*Consequences if not respected*: Crash, memory corruptions, deadlock

### Rule #4: Avoid std::function if you can

*Reason*: std::function has a performance cost and can imply memory allocation. Try to avoid it when you can pass directly a typed lambda.

*Solution*: Pass your lambda directly to submit. If you have mutual dependencies betweem the lambda, use free functions with forward declarations.

*Consequences if not respected*: Reduced performance, excessive memory allocation and poor readability.

## Rule #5: If you are using Dojio async: use continuation passing style (CSP), not blocking calls 

*Reason*: Do not block or wait for return within the RingEngine event loop. If you do, you will block the loop and destory performance

*Solution*: CSP is a style where you do chain your actions are chained by continuation (callback). That contrast with *classic* style where every funtion *return* values.

*Consequences if not respected*: Reduced performance and potentially deadlock.

### Rule #6: When using `effio::Switch::run`, do *NOT* reference local variables declared inside the `Switch::run` callback from forked child fibers

*Reason*: `Switch::run(fn)` invokes `fn(sw)` and returns from `fn` **before** awaiting the forked child fibers (`wait_children()`). Any local variable declared inside `fn`'s body is destroyed as soon as `fn` returns — often before the child fibers even start executing.

*Solution*:
- Move ownership of per-fiber state (buffers, handles, `BoxPtr`) directly into each `sw.fork(...)` lambda by value / move capture.
- When multiple child fibers must share state (counters, `Promise`, `Mutex`, `MailBox`), declare that state in the **enclosing scope outside** `Switch::run(...)` so it stays alive until `Switch::run(...)` returns (after all children have finished).

*Consequences if not respected*: Stack-use-after-return, dangling references, and memory corruption (immediately flagged by ASan).

