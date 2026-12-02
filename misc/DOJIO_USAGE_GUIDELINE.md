
# Dojio

## Best practices for Dojio usage


### Rule #1: Do *NOT* pass reference captures in the lambda associated with Dojio callbacks.


*Reason*: Asynchronous programming is notoriously tricky and it is extremly easy to create footguns with use-after-free and dangling references in callbacks.

*Solution*:
- Dojio is constructed around the idea of value semantics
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
- Use `Channel` for communicating between `Engine` with values inside or `std::variant` of values

*Consequences if not respected*: Crash, memory corruptions, deadlock



## Behavior documentation


`RingEngine::process()` selects how the queued operations are driven:
i
| Mode | Behavior |
| ---- | -------- |
| `Batch` | Process every queued operation (ring and inline, including the ones chained from callbacks) until none is left. |
| `Forever` | Like `Batch`, but returns early when `request_stop()` is called. |
| `NonBlocking` | Submit the queued operations and dispatch only the completions that are already ready; never blocks. |
| `WaitOnce` | Submit, then wait for at least one completion when operations are still pending, dispatch the ready ones and return. |
 
- 
