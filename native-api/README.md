# greenServeFE Native Module SDK

This directory is a standalone starting point for developers who want to write
native greenServeFE modules in C. It contains the public ABI header, a complete
reference module, and a small Makefile. It does not require the greenServeFE VM
source tree to compile a module.

## Files

- `module_api.h` — public ABI declarations and the exact `GSValue` value layout
  required at the module boundary. VM-owned implementation structures remain opaque.
- `module-api.c` — reference module exporting several native functions.
- `Makefile` — builds the reference module as `module_api.so`.

## Requirements

- Linux with GCC or Clang
- A C11 compiler
- A greenServeFE runtime with native-module ABI version 1

## Build

From this directory:

```sh
make
```

Or build directly:

```sh
cc -std=c11 -O2 -Wall -Wextra -Wpedantic -fPIC -shared \\
  -I. -o module_api.so module-api.c
```

The resulting shared library exports `greenServeFE_module_init`.

## Load

From a directory containing `module_api.so`, create `test.gsve`:

```gsve
import module_api;

print(module_api.version());
print(module_api.abi_version());
print(module_api.echo("Hello from a native module"));
print(module_api.type_of([1, 2, 3]));
print(module_api.sum(10, 20, 30));

define details = module_api.inspect({name: "Ada", active: true});
print(details);

define keys = module_api.object_keys({name: "Ada", language: "greenServeFE"});
print(keys);

define copied = module_api.array_copy([1, 2, 3]);
print(copied);
```

Run it with the module directory in the loader search path:

```sh
GREENSERVE_MODULE_PATH="$PWD" greenServeFE test.gsve
```

The runtime also checks the current directory and `./modules` when resolving
a module imported by its short name.

## Write your own module

Include the public header and keep a pointer to the API table supplied by the VM:

```c
#include "module_api.h"

static const GSNativeAPI *api;

static GSValue greet(GSValue *args, size_t count) {
    const char *name = count ? api->cstring(args[0]) : NULL;
    if (!name) name = "developer";

    char message[256];
    snprintf(message, sizeof message, "Hello, %s!", name);
    return api->string(message);
}

GSValue greenServeFE_module_init(const GSNativeAPI *native_api) {
    if (!native_api ||
        native_api->abi_version != GSFE_MODULE_ABI_VERSION) {
        return native_api && native_api->null
            ? native_api->null()
            : (GSValue){0};
    }

    api = native_api;

    GSValue exports = api->object();
    api->object_set(&exports, "greet", api->native(greet));
    return exports;
}
```

Build the module:

```sh
cc -std=c11 -O2 -Wall -Wextra -Wpedantic -fPIC -shared \\
  -I/path/to/native-api -o greeting.so greeting.c
```

Then use `import greeting;` in a `.gsve` file and make the directory
containing `greeting.so` available through `GREENSERVE_MODULE_PATH`.

## ABI contract

- ABI version: `1`
- Required exported symbol: `greenServeFE_module_init`
- Initializer signature: `GSValue greenServeFE_module_init(const GSNativeAPI *api)`
- The initializer must return a `V_OBJECT` containing exported module values.
- Each native function uses the signature
  `GSValue function(GSValue *arguments, size_t argument_count)`.
- Use the callbacks in `GSNativeAPI` for creating, copying, inspecting,
  retaining, and releasing values. Do not allocate or free VM-owned values
  directly.
- `GSValue` arguments are borrowed for the duration of the native call.
  Retain or copy a value before keeping it beyond that call.
- Values returned from native callbacks transfer ownership to the VM.
- Do not keep the API table or VM context beyond the lifetime of the runtime.
- Do not assume that VM internals are public or stable. The supported boundary
  is the declarations in `module_api.h`.

## API table

| Callback | Purpose |
|---|---|
| `null`, `number`, `boolean`, `string` | Construct primitive values |
| `object`, `array`, `native` | Construct containers and native functions |
| `copy`, `retain`, `release` | Manage value ownership |
| `array_push`, `array_count`, `array_get`, `array_set` | Work with arrays |
| `object_count`, `object_key`, `object_set`, `object_get` | Work with objects |
| `cstring`, `truthy`, `number_value`, `print` | Inspect or print values |
| `call` | Invoke a callable value through the VM |

Check `abi_version` before using the table. Do not assume callbacks exist
unless they are part of the ABI version your module accepts.

## Reference module exports

| Function | Description |
|---|---|
| `version()` | Returns the reference module version |
| `abi_version()` | Returns the native module ABI version |
| `echo(value)` | Returns a retained copy of its argument |
| `type_of(value)` | Returns the greenServeFE value type name |
| `sum(numbers...)` | Adds numeric arguments; returns null for non-numeric input |
| `object_keys(object)` | Returns an array of object property names |
| `inspect(value)` | Returns basic type and value metadata |
| `array_copy(array)` | Returns a shallow copy of an array |

The reference module is intended as a working starter and API demonstration.
Build and test a custom module against the runtime version you intend to support.
