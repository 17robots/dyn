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

// Copies value (a string or bytes) into Dyn's buffer, cut to fit (never splitting
// a multi-byte UTF-8 sequence for strings); returns the full size so Dyn can tell it was cut.
function give(value, pointer, capacity) {
  const isString = typeof value === 'string';
  const encoded = isString ? encoder.encode(value) : value;
  let count = Math.min(encoded.length, capacity >>> 0);
  if (isString && count < encoded.length) {
    while (count > 0 && (encoded[count] & 0xc0) === 0x80) count--;
  }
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
      .then(async (response) => ({ status: response.status, body: new Uint8Array(await response.arrayBuffer()) }))
      .catch(() => ({ status: 0, body: new Uint8Array(0) }))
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
//@import browser_ws_connect
  browser_ws_connect(url, urlSize, slot) {
    try {
      const ws = new WebSocket(text(url, urlSize));
      ws.binaryType = 'arraybuffer';
      ws.addEventListener('open', () => dispatch(slot, keep({ kind: 'open', data: '', code: 0 })));
      ws.addEventListener('message', (e) => {
        const data = typeof e.data === 'string' ? e.data : decoder.decode(new Uint8Array(e.data));
        dispatch(slot, keep({ kind: 'message', data, code: 0 }));
      });
      ws.addEventListener('error', () => dispatch(slot, keep({ kind: 'error', data: '', code: 0 })));
      ws.addEventListener('close', (e) => dispatch(slot, keep({ kind: 'close', data: e.reason ?? '', code: e.code ?? 0 })));
      return keep(ws);
    } catch { return 0; }
  },
//@import browser_ws_send_text
  browser_ws_send_text(handle, data, size) {
    try { handles[handle].send(text(data, size)); return 1; } catch { return 0; }
  },
//@import browser_ws_send_bytes
  browser_ws_send_bytes(handle, data, size) {
    try { handles[handle].send(bytes(data, size).slice()); return 1; } catch { return 0; }
  },
//@import browser_ws_close
  browser_ws_close(handle, code, reason, reasonSize) {
    try { handles[handle]?.close(code || 1000, text(reason, reasonSize)); } catch {}
  },
//@import browser_ws_state
  browser_ws_state(handle) {
    return handles[handle]?.readyState ?? 3;
  },
//@import browser_gl_context
  browser_gl_context(element) {
    const gl = handles[element]?.getContext('webgl2');
    return gl ? keep(gl) : 0;
  },
//@import browser_gl_viewport
  browser_gl_viewport(gl, x, y, w, h) {
    handles[gl].viewport(x, y, w, h);
  },
//@import browser_gl_clear_color
  browser_gl_clear_color(gl, r, g, b, a) {
    handles[gl].clearColor(r, g, b, a);
  },
//@import browser_gl_clear
  browser_gl_clear(gl, mask) {
    handles[gl].clear(mask >>> 0);
  },
//@import browser_gl_create_shader
  browser_gl_create_shader(gl, kind, src, srcSize) {
    const ctx = handles[gl];
    const sh = ctx.createShader(kind >>> 0);
    if (!sh) return 0;
    ctx.shaderSource(sh, text(src, srcSize));
    ctx.compileShader(sh);
    if (!ctx.getShaderParameter(sh, ctx.COMPILE_STATUS)) {
      console.error(ctx.getShaderInfoLog(sh) || 'WebGL shader compile error');
      ctx.deleteShader(sh);
      return 0;
    }
    return keep(sh);
  },
//@import browser_gl_create_program
  browser_gl_create_program(gl, vert, frag) {
    const ctx = handles[gl];
    const prog = ctx.createProgram();
    if (!prog) return 0;
    ctx.attachShader(prog, handles[vert]);
    ctx.attachShader(prog, handles[frag]);
    ctx.linkProgram(prog);
    if (!ctx.getProgramParameter(prog, ctx.LINK_STATUS)) {
      console.error(ctx.getProgramInfoLog(prog) || 'WebGL program link error');
      ctx.deleteProgram(prog);
      return 0;
    }
    return keep(prog);
  },
//@import browser_gl_use_program
  browser_gl_use_program(gl, program) {
    handles[gl].useProgram(handles[program]);
  },
//@import browser_gl_create_buffer
  browser_gl_create_buffer(gl, target, data, size, usage) {
    const ctx = handles[gl];
    const buf = ctx.createBuffer();
    if (!buf) return 0;
    ctx.bindBuffer(target >>> 0, buf);
    ctx.bufferData(target >>> 0, bytes(data, size).slice(), usage >>> 0);
    return keep(buf);
  },
//@import browser_gl_vertex_attrib
  browser_gl_vertex_attrib(gl, program, name, nameSize, size, stride, offset) {
    const ctx = handles[gl];
    const loc = ctx.getAttribLocation(handles[program], text(name, nameSize));
    if (loc < 0) return;
    ctx.enableVertexAttribArray(loc);
    ctx.vertexAttribPointer(loc, size, ctx.FLOAT, false, stride, offset);
  },
//@import browser_gl_uniform_1f
  browser_gl_uniform_1f(gl, program, name, nameSize, v) {
    const ctx = handles[gl];
    const loc = ctx.getUniformLocation(handles[program], text(name, nameSize));
    if (loc !== null) ctx.uniform1f(loc, v);
  },
//@import browser_gl_draw_arrays
  browser_gl_draw_arrays(gl, mode, first, count) {
    handles[gl].drawArrays(mode >>> 0, first, count);
  },
//@import browser_audio_context
  browser_audio_context() {
    const Ctor = globalThis.AudioContext || globalThis.webkitAudioContext;
    if (!Ctor) return 0;
    try { return keep(new Ctor()); } catch { return 0; }
  },
//@import browser_audio_resume
  browser_audio_resume(ctx) {
    handles[ctx]?.resume?.();
  },
//@import browser_audio_time
  browser_audio_time(ctx) {
    return handles[ctx]?.currentTime ?? 0;
  },
//@import browser_audio_oscillator
  browser_audio_oscillator(ctx, wave, freq) {
    const types = ['sine', 'square', 'sawtooth', 'triangle'];
    const osc = handles[ctx].createOscillator();
    osc.type = types[wave] ?? 'sine';
    osc.frequency.value = freq;
    return keep(osc);
  },
//@import browser_audio_gain
  browser_audio_gain(ctx, value) {
    const g = handles[ctx].createGain();
    g.gain.value = value;
    return keep(g);
  },
//@import browser_audio_connect
  browser_audio_connect(src, dst) {
    handles[src].connect(handles[dst]);
  },
//@import browser_audio_connect_destination
  browser_audio_connect_destination(ctx, src) {
    handles[src].connect(handles[ctx].destination);
  },
//@import browser_audio_start
  browser_audio_start(node, when) {
    handles[node].start(when);
  },
//@import browser_audio_stop
  browser_audio_stop(node, when) {
    handles[node].stop(when);
  },
//@import browser_audio_set_param
  browser_audio_set_param(node, kind, value) {
    const n = handles[node];
    if (kind === 0 && n?.frequency) n.frequency.value = value;
    else if (kind === 1 && n?.gain) n.gain.value = value;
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
    if (!response.ok) throw new Error(`Failed to load wasm (${response.status})`);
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
