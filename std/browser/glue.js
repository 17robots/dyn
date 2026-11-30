// The JavaScript side of std/browser. `dyn build --target wasm32-browser`
// writes APP.js from this file: everything before the first "//@import"
// line, then the block of each browser_ import the module has (and no
// other), then everything after "//@end". Each block is one property of
// the `env` import object. Pointers and sizes arrive as i32: `>>> 0` makes
// them unsigned.
const decoder = new TextDecoder();
const encoder = new TextEncoder();
let memory = null;
let exports = null;
// JavaScript values Dyn holds by handle; 0 is no value.
const handles = [undefined];
const vacant = [];

function keep(value) {
  const handle = vacant.length ? vacant.pop() : handles.length;
  handles[handle] = value;
  return handle;
}

function release(handle) {
  if (handle > 0 && handle < handles.length && handles[handle] !== undefined) {
    handles[handle] = undefined;
    vacant.push(handle);
  }
}

// A fresh view each time: memory.grow detaches older ones.
function bytes(pointer, size) {
  return new Uint8Array(memory.buffer, pointer >>> 0, size >>> 0);
}

function text(pointer, size) {
  return size >>> 0 ? decoder.decode(bytes(pointer, size)) : '';
}

// Copies value (a string or bytes) into Dyn's buffer, cut to fit; returns
// the full size so Dyn can tell it was cut.
function give(value, pointer, capacity) {
  const encoded = typeof value === 'string' ? encoder.encode(value) : value;
  const count = Math.min(encoded.length, capacity >>> 0);
  if (count) bytes(pointer, count).set(encoded.subarray(0, count));
  return encoded.length;
}

// A property by dotted name: "clientX", "target.value".
function property(value, name) {
  for (const part of name.split('.')) {
    if (value === undefined || value === null) return undefined;
    value = value[part];
  }
  return value;
}

// Runs a listener's callback with the event, then drops the event handle.
function dispatch(slot, event) {
  try {
    exports.browser_dispatch(slot, event);
  } finally {
    release(event);
  }
}

const env = {
//@import browser_console_write
  browser_console_write(level, data, size) {
    const line = text(data, size);
    if (level === 2) console.error(line);
    else if (level === 1) console.warn(line);
    else console.log(line);
  },
//@import browser_timer_start
  browser_timer_start(milliseconds, repeat, slot) {
    const handle = keep(null);
    const fire = () => {
      if (!repeat) release(handle);
      dispatch(slot, 0);
    };
    handles[handle] = { repeat, id: repeat ? setInterval(fire, milliseconds >>> 0) : setTimeout(fire, milliseconds >>> 0) };
    return handle;
  },
//@import browser_timer_stop
  browser_timer_stop(handle) {
    const timer = handles[handle];
    if (!timer) return;
    if (timer.repeat) clearInterval(timer.id);
    else clearTimeout(timer.id);
    release(handle);
  },
//@import browser_animation_frame
  browser_animation_frame(slot) {
    return requestAnimationFrame((time) => dispatch(slot, keep({ time })));
  },
//@import browser_now
  browser_now() {
    return performance.now();
  },
//@import browser_event_number
  browser_event_number(event, name, size) {
    const value = property(handles[event], text(name, size));
    return typeof value === 'number' ? value : typeof value === 'boolean' ? Number(value) : Number(value) || 0;
  },
//@import browser_event_text
  browser_event_text(event, name, size, buffer, capacity) {
    const value = property(handles[event], text(name, size));
    return give(value === undefined || value === null ? '' : String(value), buffer, capacity);
  },
//@import browser_event_prevent_default
  browser_event_prevent_default(event) {
    handles[event]?.preventDefault?.();
  },
//@import browser_event_target
  browser_event_target(event) {
    const target = handles[event]?.target;
    return target ? keep(target) : 0;
  },
//@import browser_release
  browser_release(handle) {
    release(handle);
  },
//@import browser_dom_body
  browser_dom_body() {
    return keep(document.body);
  },
//@import browser_dom_by_id
  browser_dom_by_id(id, size) {
    const element = document.getElementById(text(id, size));
    return element ? keep(element) : 0;
  },
//@import browser_dom_create
  browser_dom_create(tag, size) {
    return keep(document.createElement(text(tag, size)));
  },
//@import browser_dom_append
  browser_dom_append(parent, child) {
    handles[parent].appendChild(handles[child]);
  },
//@import browser_dom_remove
  browser_dom_remove(element) {
    handles[element].remove();
  },
//@import browser_dom_set_text
  browser_dom_set_text(element, data, size) {
    handles[element].textContent = text(data, size);
  },
//@import browser_dom_set_attribute
  browser_dom_set_attribute(element, name, nameSize, value, valueSize) {
    handles[element].setAttribute(text(name, nameSize), text(value, valueSize));
  },
//@import browser_dom_set_style
  browser_dom_set_style(element, name, nameSize, value, valueSize) {
    handles[element].style.setProperty(text(name, nameSize), text(value, valueSize));
  },
//@import browser_dom_value
  browser_dom_value(element, buffer, capacity) {
    return give(String(handles[element].value ?? ''), buffer, capacity);
  },
//@import browser_dom_listen
  browser_dom_listen(element, name, size, slot) {
    handles[element].addEventListener(text(name, size), (event) => dispatch(slot, keep(event)));
    return 0;
  },
//@import browser_fetch
  browser_fetch(method, methodSize, url, urlSize, body, bodySize, slot) {
    const init = { method: text(method, methodSize) || 'GET' };
    if (bodySize >>> 0) init.body = bytes(body, bodySize).slice();
    fetch(text(url, urlSize), init)
      .then(async (response) => ({ status: response.status, body: new Uint8Array(await response.arrayBuffer()) }),
        () => ({ status: 0, body: new Uint8Array(0) }))
      .then((reply) => dispatch(slot, keep(reply)));
  },
//@import browser_fetch_status
  browser_fetch_status(reply) {
    return handles[reply]?.status ?? 0;
  },
//@import browser_fetch_size
  browser_fetch_size(reply) {
    return handles[reply]?.body.length ?? 0;
  },
//@import browser_fetch_read
  browser_fetch_read(reply, buffer, capacity) {
    return give(handles[reply]?.body ?? new Uint8Array(0), buffer, capacity);
  },
//@import browser_canvas_context
  browser_canvas_context(element) {
    return keep(handles[element].getContext('2d'));
  },
//@import browser_canvas_size
  browser_canvas_size(element, height) {
    return height ? handles[element].height : handles[element].width;
  },
//@import browser_canvas_style
  browser_canvas_style(context, stroke, css, size) {
    handles[context][stroke ? 'strokeStyle' : 'fillStyle'] = text(css, size);
  },
//@import browser_canvas_font
  browser_canvas_font(context, css, size) {
    handles[context].font = text(css, size);
  },
//@import browser_canvas_line_width
  browser_canvas_line_width(context, width) {
    handles[context].lineWidth = width;
  },
//@import browser_canvas_rect
  browser_canvas_rect(context, kind, x, y, width, height) {
    const c = handles[context];
    if (kind === 0) c.fillRect(x, y, width, height);
    else if (kind === 1) c.strokeRect(x, y, width, height);
    else c.clearRect(x, y, width, height);
  },
//@import browser_canvas_path
  browser_canvas_path(context, kind) {
    const c = handles[context];
    if (kind === 0) c.beginPath();
    else if (kind === 1) c.closePath();
    else if (kind === 2) c.fill();
    else c.stroke();
  },
//@import browser_canvas_point
  browser_canvas_point(context, line, x, y) {
    if (line) handles[context].lineTo(x, y);
    else handles[context].moveTo(x, y);
  },
//@import browser_canvas_arc
  browser_canvas_arc(context, x, y, radius, start, end) {
    handles[context].arc(x, y, radius, start, end);
  },
//@import browser_canvas_text
  browser_canvas_text(context, data, size, x, y) {
    handles[context].fillText(text(data, size), x, y);
  },
//@import browser_canvas_pixels
  browser_canvas_pixels(context, data, width, height, x, y) {
    const pixels = new Uint8ClampedArray(bytes(data, width * height * 4));
    handles[context].putImageData(new ImageData(pixels, width, height), x, y);
  },
//@end
};

// Instantiates the module (options.wasm: a URL, a Response, or the bytes;
// by default the .wasm beside this file), with options.imports added to
// `env` for the program's own extern fns, then runs initialization and
// main. Returns the instance.
export async function start(options = {}) {
  const source = options.wasm ?? new URL('@WASM@', import.meta.url);
  const imports = { env: { ...env, ...options.imports } };
  let result;
  if (typeof source === 'string' || source instanceof URL || source instanceof Response) {
    const response = source instanceof Response ? source : await fetch(source);
    result = await WebAssembly.instantiate(await response.arrayBuffer(), imports);
  } else {
    result = await WebAssembly.instantiate(source, imports);
  }
  exports = result.instance.exports;
  memory = exports.memory;
  exports.dyn_initialize();
  if (exports.main) exports.main();
  return result.instance;
}
