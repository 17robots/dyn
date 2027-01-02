"""LLDB pretty-printers for Dyn debug builds.

Load with `command script import <sdk>/share/lldb/dyn.py` (or add that line to
`~/.lldbinit`). Slices and strings are described as `{data, len}` structs;
these formatters bound reads by `len` instead of scanning for a NUL byte.
"""

DEFAULT_MAX_ELEMENTS = 200


def _escape_bytes(raw: bytes, truncated: bool) -> str:
    text = raw.decode("utf-8", "backslashreplace")
    text = (
        text.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\t", "\\t")
    )
    return '"%s"%s' % (text, "..." if truncated else "")


def _slice_fields(valobj):
    if valobj is None or not valobj.IsValid():
        return None
    val = valobj.GetNonSyntheticValue()
    data = val.GetChildMemberWithName("data")
    length = val.GetChildMemberWithName("len")
    if data is None or length is None or not data.IsValid() or not length.IsValid():
        return None
    n = length.GetValueAsUnsigned(0)
    addr = data.GetValueAsUnsigned(0)
    return data, addr, n


def format_string_summary(valobj, max_elements: int = DEFAULT_MAX_ELEMENTS) -> str:
    parts = _slice_fields(valobj)
    if parts is None:
        return ""
    data, addr, length = parts
    if length == 0:
        return '""'
    if addr == 0:
        return "<null, len=%d>" % length
    shown = min(length, max_elements)
    process = valobj.GetProcess()
    if process is None or not process.IsValid():
        return "<no process, len=%d>" % length
    try:
        import lldb

        error = lldb.SBError()
        raw = process.ReadMemory(addr, shown, error)
        if not error.Success() or raw is None:
            return "<unreadable 0x%x, len=%d>" % (addr, length)
    except Exception:
        return "<unreadable 0x%x, len=%d>" % (addr, length)
    return _escape_bytes(bytes(raw), shown < length)


def string_summary(valobj, internal_dict=None):
    return format_string_summary(valobj)


def slice_summary(valobj, internal_dict=None):
    parts = _slice_fields(valobj)
    if parts is None:
        return ""
    data, addr, length = parts
    pointee = data.GetType().GetPointeeType()
    if pointee is not None and pointee.IsValid():
        name = pointee.GetCanonicalType().GetName()
        if pointee.GetByteSize() == 1 and name in ("u8", "char", "unsigned char", "const u8", "const char"):
            return format_string_summary(valobj)
    return "len %d" % length


class SliceSyntheticProvider:
    def __init__(self, valobj, internal_dict=None):
        self.valobj = valobj
        self.data = None
        self.addr = 0
        self.length = 0
        self.elem_type = None
        self.elem_size = 0
        self.update()

    def update(self):
        parts = _slice_fields(self.valobj)
        if parts is None:
            self.data = None
            self.addr = 0
            self.length = 0
            self.elem_type = None
            self.elem_size = 0
            return False
        self.data, self.addr, self.length = parts
        self.elem_type = self.data.GetType().GetPointeeType()
        self.elem_size = self.elem_type.GetByteSize() if self.elem_type.IsValid() else 0
        return False

    def num_children(self):
        if self.addr == 0 or self.elem_size == 0:
            return 0
        return min(self.length, DEFAULT_MAX_ELEMENTS)

    def has_children(self):
        return self.num_children() > 0

    def get_child_index(self, name):
        if name.startswith("[") and name.endswith("]"):
            try:
                return int(name[1:-1])
            except ValueError:
                return -1
        return -1

    def get_child_at_index(self, index):
        if index < 0 or index >= self.num_children():
            return None
        offset = index * self.elem_size
        return self.data.CreateChildAtOffset("[%d]" % index, offset, self.elem_type)


def __lldb_init_module(debugger, internal_dict):
    module_name = __name__
    debugger.HandleCommand(
        'type summary add -w dyn -x "^str$" -F %s.string_summary' % module_name
    )
    debugger.HandleCommand(
        'type summary add -w dyn -x "^\\[\\].*$" -F %s.slice_summary' % module_name
    )
    debugger.HandleCommand(
        'type synthetic add -w dyn -x "^\\[\\](?!const u8$|u8$).*$" -l %s.SliceSyntheticProvider'
        % module_name
    )
    debugger.HandleCommand("type category enable dyn")
