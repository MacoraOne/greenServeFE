# greenServeFE

**Version: 1.1.2**
**greenServeFE** (greenServe Fast Execution) is the VM-based execution engine for the greenServe language.

It keeps the greenServe lexer/parser language model but replaces recursive AST evaluation with compiled bytecode and an explicit virtual machine.

## Architecture

```
.gsve
  -> lexer
  -> parser / AST
  -> compiler
  -> GSCode bytecode
  -> VM
  -> values / environments / native functions
```

The execution architecture is inspired by ideas visible in CPython's current source—code objects, instruction streams, constants and names tables, instruction pointers, operand stacks, frames and opcode dispatch. It is an independent greenServe implementation and does not copy CPython implementation code.

The current greenSERVE repository uses the simpler lexer -> parser -> recursive evaluator architecture. greenServeFE keeps that frontend language structure while moving execution into a bytecode compiler and VM.

## VM

A `GSCode` contains instructions, constants, names, child function code objects and parameter metadata.

Each instruction has an opcode, integer argument and source line:

```c
typedef struct {
    uint8_t op;
    int32_t arg;
    int line;
} GSInstr;
```

Frames keep an instruction pointer, code object, operand-stack base and lexical environment.

The VM currently supports:

- numbers, strings, booleans and null;
- arrays and objects;
- arithmetic and comparisons;
- logical operators;
- assignment, indexing and members;
- if/else;
- while;
- for/in;
- break and continue;
- functions, recursion and captured environments;
- native functions;
- deeply nested arrays and objects with chained member/index updates;
- recursive `clone` for independent nested data;
- object merging and own-key checks;
- lightweight class descriptors with default fields, methods, inheritance, instance creation, and `instanceof` checks (methods receive `self` explicitly);
- import/from-import for the built-in module layer;
- bytecode disassembly and execution tracing.

Built-ins include `print`, `show`, `interact`, `len`, `str`, `num`, `type`, `range`, `push`, `pop`, `keys`, `values`, `contains`, `clone`, `merge`, `has`, `class`, `new`, and `instanceof`. `interact(prompt?)` optionally writes a prompt to standard output, reads one line from standard input, removes the line ending, and returns the entered text as a string. It returns `null` when standard input reaches end-of-file. Class methods are ordinary functions that receive their instance explicitly as the first argument; this lightweight model does not imply automatic receiver binding or constructor dispatch. Logical `&&` and `||` use short-circuit evaluation, so the right operand is skipped when the left operand determines the result.

The `server` import currently exposes the VM-native print/show surface. The existing greenSERVE Node.js HTTP/server bridge is deliberately kept as a separate host-runtime integration step rather than falsely claiming that its full networking implementation has already been ported to the new VM ABI.


## GSVE-generated websites: `construct` + `server`

The native `construct` module lets a `.gsve` program build complete HTML documents, compose safe HTML elements and navigation links, insert escaped template values, and attach CSS and JavaScript. The existing `server` module serves those generated strings through normal HTTP routes, so pages and route logic stay in GSVE instead of being maintained as separate HTML/CSS/JavaScript files.

Build the two native modules using **Actions → Build construct and server modules → Run workflow**. The workflow is manual-only and produces `construct.so`, `server.so`, a ZIP package, the GSVE example, and SHA-256 checksums. Install both shared objects in a directory searched by greenServeFE's native module loader.

Example:

```gsve
import construct;
import server;

define body = construct.element("h1", "Hello from GSVE") +
    construct.element("p", "This page was built by the construct module.") +
    construct.link("About", "/about");

define page = construct.page({
    title: "My greenServeFE site",
    body: "<nav>" + construct.link("Home", "/") +
          construct.link("About", "/about") + "</nav><main>" + body + "</main>",
    css: "main{padding:1rem}h1{color:seagreen}",
    js: "console.log('GSVE page loaded');"
});

func home(req, res) {
    res.html(page);
}

func about(req, res) {
    res.html(construct.page({
        title: "About",
        body: "<main>" + construct.element("h1", "About") +
              construct.link("Back home", "/") + "</main>"
    }));
}

server.get("/", home);
server.get("/about", about);
server.serve(".", 8080, {static: false, host: "0.0.0.0"});
```

Construct exports `page(options)` / `document(options)`, `element(tag, text, attrs?)`, `meta(name, content)`, `link(label, href)`, `escape(value)`, `style(css)`, `script(js)`, and `render(template, data)`. `page` accepts `title`, `body`, `css`, `js`, and `lang`; `body`, CSS, and JavaScript are intentionally raw insertion points for trusted source code, while titles, element text, link labels/URLs, metadata values, and `render` values are HTML-escaped. `element` supports semantic layout, table, form, media, and accessibility tags. Its optional third argument is an attribute object; only allowlisted inert attributes plus validated `data-*` / `aria-*` attributes are emitted, event-handler attributes are never accepted, and URL-bearing attributes reject unsafe schemes. Void elements such as `input`, `img`, and `br` are emitted without closing tags. `meta` accepts a curated set of SEO/social metadata names.

The server runtime is version **1.0.7**. Binary request bodies are preserved by length and exposed as Base64 in `req.bodyBase64` (with the original byte count in `req.bodySize`) for non-text content types. This makes browser uploads of PDFs, images, archives, and other binary files safe without passing NUL-containing data through a GSVE string. Save an upload with `server.save_upload(req.bodyBase64, "uploads/file.bin", maxBytes?)`. The destination is relative to the server working directory, parent directories must already exist, existing files are not overwritten, and directory/file symlinks are not followed. The request body limit defaults to 16 MiB and can be configured up to 64 MiB with `max_body_size` in `server.serve`.

Raw browser upload example:

```html
<input id="upload" type="file">
<script>
document.querySelector("#upload").addEventListener("change", async (event) => {
    const file = event.target.files[0];
    if (!file) return;
    const response = await fetch("/upload", {
        method: "POST",
        headers: { "Content-Type": "application/octet-stream" },
        body: file
    });
    console.log(await response.json());
});
</script>
```

GSVE route example (create the `uploads` directory before starting the server):

```gsve
func upload_file(req, res) {
    if (req.bodySize <= 0 || req.bodySize > 8388608) {
        res.status(413);
        res.json({ok: false, error: "Upload size is not allowed"});
        return;
    }
    define saved = server.save_upload(req.bodyBase64, "uploads/incoming.bin", 8388608);
    if (!saved) {
        res.status(400);
        res.json({ok: false, error: "Upload could not be saved"});
        return;
    }
    res.json({ok: true, bytes: req.bodySize});
}

server.post("/upload", upload_file);
server.serve(".", 8080, {
    host: "0.0.0.0",
    workers: 8,
    backlog: 2048,
    max_body_size: 8388608,
    max_keep_alive_requests: 200,
    request_timeout: 30,
    static: false
});
```

The prefork worker pool, keep-alive handling, gzip response compression, configurable backlog, request timeouts, worker recycling, and optional `SO_REUSEPORT` remain available for concurrent website traffic. Worker count should be tuned to the deployment's CPU and memory limits; increasing it without capacity planning can reduce performance.

The server module also adds `server.page(path, html)` for registering a fixed HTML string as a GET route. For request-dependent pages, use `server.get(path, handler)` and call `res.html(generatedPage)` inside the handler. Response handlers now include `res.send(value)`, `res.text(value)`, `res.json(value)`, `res.jsonp(value, callback)`, `res.noContent()`, `res.redirect(url)`, `res.sendFile(path)`, and `res.download(path, filename?)`, alongside status/header/cookie/type/template helpers. JSONP callbacks are restricted to dotted JavaScript identifier names; redirects reject CR/LF and unsupported URL schemes; download filenames are restricted to safe filename characters. `server.info()` reports the added response capabilities. The listener also keeps multiple server option strings alive simultaneously so TLS certificate/key and host/index settings do not overwrite each other. These APIs are native C implementations, but they still need the repository's manual build workflow and runtime tests before being treated as production-ready. See [the working GSVE example](examples/constructed-site.gsve).

## Interactive terminal input

Use the core `interact()` built-in to pause a running `.gsve` program and read one line from standard input. An optional prompt is printed without adding a newline, then flushed so it appears before the program waits for input. The returned value is a string; line-ending characters are removed. If standard input is closed or exhausted, `interact()` returns `null`.

```gsve
define name = interact("What is your name? ");
print("Hello, " + name + "!");

define age_text = interact("How old are you? ");
define age = num(age_text);
print("Next year you will be " + str(age + 1) + ".");
```

Input is read from the process standard input, so it also works with redirected or piped input in shell environments. The feature is implemented as a VM built-in; it does not add a keyword, opcode, or change the native module ABI.

## VM profiler

Use `./greenServeFE --profile program.gsve` to report executed opcode counts, hot source lines, elapsed time, VM stack/frame peaks, and inclusive per-function timing. See [the profiler reference](docs/reference/profiler.md) for interpretation and current limits.

## Native utility modules

Native modules are built as Linux x86-64 shared objects. Each module has its own manually maintained GitHub Actions workflow under `.github/workflows/`; open **Actions**, select the matching workflow, and choose **Run workflow** to build its artifact. The workflows package the `.so`, C source, and SHA-256 checksums.

| Module | Exported utilities |
|---|---|
| `gsnum` | Numerical helpers (existing module) |
| `gs_table` | Formatted tables (existing module) |
| `gs_string` | `lower`, `upper`, `trim`, `contains`, `starts_with`, `ends_with` |
| `gs_json` | `stringify` for VM values |
| `gs_path` | `join`, `basename`, `dirname`, `extension` |
| `gs_time` | `now`, `format`, `utc` |
| `gs_random` | `seed`, `integer`, `fraction` (not for cryptographic security) |
| `gs_uuid` | UUID helper (existing module) |
| `gs_validate` | Validation helpers (existing module) |
| `gs_env` | Environment variable `get`, `has`, `set`, `unset` |
| `gs_hash` | `fnv1a`, `djb2`, `same_hash` (non-cryptographic hashes) |
| `gs_base64` | `encode`, `decode` |
| `gs_math` | `abs`, `floor`, `ceil`, `round`, `sqrt`, `log`, `log10`, `exp`, `pow`, `min`, `max`, `clamp`, `pi`, `e` |
| `gs_csv` | `parse`, `stringify` for CSV text and arrays of string fields |
| `gs_url` | `encode`, `decode`, `query_encode`, `query_decode` |
| `gs_file` | `exists`, `read_text`, `write_text`, `append_text`, `size` |

Example usage (after building and installing the corresponding module where the VM can find it):

```gsve
import gs_math;
import gs_url;

print(gs_math.sqrt(81));
print(gs_url.query_encode("hello world & greenServeFE"));
```

**Security note:** `gs_file` reads and writes paths with the permissions of the process running greenServeFE. Only import it for trusted scripts; it is not a sandbox. `gs_random` and `gs_hash` are general-purpose utilities, not cryptographic security tools.


## Native AI workspace: `gs_cortex`

`gs_cortex` is an independently imported native C module for AI-oriented work in greenServeFE. It does **not** modify the language syntax, compiler, VM, or module ABI, and it has no Python or TensorFlow runtime dependency. Import it like any other native module after building and installing `gs_cortex.so`.

The module keeps backward-compatible top-level utilities and also exposes grouped APIs:

- `gs_cortex.data`: fetch web content, extract HTML text/tags, clean text, flatten JSON text, tokenize, ingest supported files, and append JSONL dataset records.
- `gs_cortex.tensor`: inspect matrix shape, create zero matrices, add matrices, multiply matrices, transpose matrices, calculate vector dot products, and apply ReLU/sigmoid activations to numeric vectors or matrices.
- `gs_cortex.workspace()`: report the native workspace version and current capability status.
- Existing top-level `train`, `generate`, and `model_info`: a small weighted-bigram text baseline, retained as a demonstration model—not a deep-learning system.

Example greenServeFE script:

```gsve
import gs_cortex;

print(gs_cortex.workspace());

let a = [[1, 2], [3, 4]];
let b = [[5, 6], [7, 8]];
print(gs_cortex.tensor.shape(a));
print(gs_cortex.tensor.matmul(a, b));
print(gs_cortex.tensor.transpose(a));
print(gs_cortex.tensor.relu([[-2, 3], [4, -5]]));
print(gs_cortex.tensor.sigmoid([0, 1, -1]));

let page = gs_cortex.data.scrape("https://example.com");
if (page.ok) {
    print(gs_cortex.data.tokenize(page.text));
}
```

The current tensor API uses nested arrays of numbers and validates rectangular matrix shapes. Matrix operations are bounded to avoid unreasonably large allocations. Web ingestion depends on libcurl. The module is an initial native foundation, not yet equivalent to mature Python libraries such as NumPy, PyTorch, or scikit-learn. Separate modules now provide initial optimizer kernels, mini-batches, train/test splitting, basic losses, a dense forward pass, and evaluation metrics; general reverse-mode automatic differentiation, multi-layer training, GPU execution, richer dataset loaders, experiment tracking, and versioned model checkpoints remain future work.

**Design rule:** add future AI/ML capabilities as native module APIs or separate native modules. Keep greenServeFE core language and VM unchanged.

## Additional native modules

Five additional native modules are now implemented as independent C sources and have individual manually triggered GitHub Actions workflows. Their workflows build Linux x86-64 shared objects, package the source and ABI headers, and include SHA-256 checksums.

| Module | Exports | Build dependency |
|---|---|---|
| `gs_http` | `request`, `get`, `post` | libcurl |
| `gs_crypto` | `sha256`, `sha512`, `random_bytes` | OpenSSL libcrypto |
| `gs_db` | `open`, `close`, `exec`, `query`, `error` | SQLite |
| `gs_log` | `log`, `debug`, `info`, `warn`, `error` | libc |
| `gs_form` | `trim`, `required`, `is_email`, `to_number`, `to_bool`, `min_length`, `max_length`, `in_range` | libc and libm |

Open **Actions** and manually run the matching `Build gs_...` workflow to produce its ZIP artifact. The workflows build the shared objects but do not automatically install them into the VM's module directory.

### API notes

- `gs_http.request(method, url, body?, headers?)` returns an object containing `status`, `ok`, `body`, `headers`, and `error`. TLS certificate/hostname verification is enabled; redirects are limited to five, connect timeout is 10 seconds, and total timeout is 30 seconds.
- `gs_crypto.random_bytes(count)` returns cryptographically secure random bytes encoded as lowercase hexadecimal; the accepted count is 1–4096 bytes. Do not use `gs_hash` for cryptographic purposes.
- `gs_db.open(path)` returns a numeric connection handle. Use `gs_db.exec(handle, sql, params?)` and `gs_db.query(handle, sql, params?)`; `params` is an array bound to SQLite placeholders. Values returned from BLOB columns are lowercase hexadecimal strings. Close connections with `gs_db.close(handle)`.
- `gs_log` writes JSON-lines records to standard error. The optional context argument supports string, number, and boolean values; other values are emitted as `null`.
- `gs_form.to_number` and `gs_form.to_bool` return null for invalid input. Email validation is a practical format check, not proof that an address exists.

See [the native module roadmap](docs/ROADMAP.md) for dependencies, constraints, and remaining validation work.

## Build

```text
make clean all
./greenServeFE test.gsve
./greenServeFE --dump test.gsve
./greenServeFE --trace test.gsve
./greenServeFE --profile test.gsve
```

The included test exercises bytecode execution through iteration, arithmetic, a function call, arrays, objects and conditional execution.


## Unified native AI/ML module

The eight AI/ML C implementations are consolidated into one native shared-library module, `gs_brain`. The greenServeFE language, compiler, VM, value representation, and `GSNativeAPI` ABI remain unchanged. All subsystem APIs are exposed as namespaces from the single module:

| Namespace | Main capabilities |
|---|---|
| `gs_brain.array` | Matrix operations, dot/matrix multiplication, reductions, statistics |
| `gs_brain.neural` | Linear and small dense ReLU regression, prediction, activations, losses |
| `gs_brain.optimizer` | SGD, momentum, Adam update kernels, gradient clipping |
| `gs_brain.dataset` | Seeded shuffling, mini-batches, one-hot encoding, train/test splits |
| `gs_brain.learn` | Logistic regression, standardization, regression/classification metrics |
| `gs_brain.autograd` | Scalar reverse-mode computation graph and backward propagation |
| `gs_brain.checkpoint` | Versioned numeric-vector save/load with checksum validation |
| `gs_brain.cortex` | Text/data ingestion, cleaning, tokenization, token counts, workspace helpers |

Example (after installing the compiled `gs_brain.so` where greenServeFE loads native modules):

```gsve
import gs_brain;

print(gs_brain.array.shape([[1, 2], [3, 4]]));
print(gs_brain.array.matmul([[1, 2], [3, 4]], [[5, 6], [7, 8]]));
print(gs_brain.cortex.workspace());
```

Run **Actions → Build gs_brain native AI module → Run workflow** to compile and package one Linux x86-64 shared library. The workflow is manually triggered and uploads `gs_brain.so`, source, ABI headers, a ZIP archive, and SHA-256 checksums. A successful compile/package job does not by itself establish runtime integration or numerical conformance. This is a CPU-first foundation, not full API parity with NumPy, PyTorch, or scikit-learn. See [the AI ecosystem plan](docs/AI-ECOSYSTEM.md) and [AI ecosystem news](docs/AI-NEWS.md).



## General-purpose native modules

These modules use the existing `GSNativeAPI` ABI and are built independently. Their Linux x86-64 workflows install the required system development libraries and upload the compiled shared library, source, ABI headers, ZIP package, and SHA-256 checksums.

| Module | Namespace and main APIs | Build dependency |
|---|---|---|
| Archive | `archive.list`, `create`, `extract`, `verify` | libarchive |
| Image | `image.info`, `convert`, `resize`, `crop`, `rotate`, `flip`, `flop`, `grayscale`, `negate`, `blur`, `sharpen`, `modulate`, `edge` | ImageMagick MagickWand |
| Graphics | `graphics.create`, `clear`, `color`, `point`, `line`, `rectangle`, `circle`, `text`, `present`, `save`, `size`, `release` | SDL2 and SDL2_ttf |
| System | `system.info`, `env_get/set/unset`, `cwd`, `chdir`, `sleep`, `stat`, `disk`, `listdir`, `processes`, `spawn`, `run`, `kill`, `mkdir`, `remove` | Linux/POSIX system APIs |

Example:

```gsve
import archive;
import image;
import graphics;
import system;

print(system.info());
print(archive.list("backup.zip"));
print(image.info("photo.png"));

define canvas = graphics.create(800, 600);
graphics.clear(canvas, 255, 255, 255);
graphics.color(canvas, 20, 80, 160);
graphics.rectangle(canvas, 40, 40, 300, 180, true);
graphics.save(canvas, "drawing.bmp");
graphics.release(canvas);
```

Archive extraction rejects absolute and parent-traversal paths. Image operations use ImageMagick-supported formats. Graphics renders to an off-screen SDL surface and saves BMP output; text rendering requires a valid font file path. The System module exposes Linux/POSIX process and filesystem facilities; process execution accepts an argument array and does not invoke a shell implicitly.

The build workflows validate compilation and the exported native-module entry point. They do not replace runtime integration tests on the target greenServeFE installation.
