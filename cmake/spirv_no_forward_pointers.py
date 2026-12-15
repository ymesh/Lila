"""Removes OpTypeForwardPointer from a SPIR-V module by declaring every type before its first use, in place.

Intel's Vulkan shader compiler (igc64.dll, 101.7092 on Xe-LP) crashes on some modules that forward declare a pointer to
a struct, which Slang does for every struct pointer in a push constant. A module whose types are recursive (a struct
that points to itself) needs the forward pointer and is left as it is, with a message.

Usage: spirv_no_forward_pointers.py <module.spv>
"""
import heapq
import struct
import sys

OP_FUNCTION = 54
OP_FORWARD_POINTER = 39
OP_LINE, OP_NO_LINE = 8, 317

# Operand word positions (after the opcode word) that hold ids, per opcode; None means every operand word from 1.
TYPE_DEPS = {
    19: (), 20: (), 21: (), 22: (), 26: (), 5341: (), 4472: (),  # void, bool, int, float, sampler, AS, ray query
    23: (1,), 24: (1,), 25: (1,), 27: (1,), 28: (1, 2), 29: (1,), 32: (2,),  # vector, matrix, image, sampled, arrays, pointer
    30: None, 33: None,  # struct, function
    5345: (), 4456: (),  # misc opaque types
}
# Instructions with a result type and result id: the type is a dependency, then these operand positions (after the id).
VALUE_DEPS = {1: (), 41: (), 42: (), 43: (), 46: (), 48: (), 49: (), 50: (), 44: None, 51: None, 59: "var"}


def instructions(words):
    i = 5
    while i < len(words):
        n = words[i] >> 16
        yield words[i:i + n]
        i += n


def defines_and_deps(ins):
    op = ins[0] & 0xFFFF
    if op in TYPE_DEPS:
        rid = ins[1]
        spec = TYPE_DEPS[op]
        deps = list(ins[2:]) if spec is None else [ins[1 + k] for k in spec if 1 + k < len(ins)]
        return rid, deps
    if op in VALUE_DEPS:
        rtype, rid = ins[1], ins[2]
        spec = VALUE_DEPS[op]
        if spec == "var":
            deps = [rtype] + ([ins[4]] if len(ins) > 4 else [])
        elif spec is None:
            deps = [rtype] + list(ins[3:])
        else:
            deps = [rtype]
        return rid, deps
    if op == 52:  # OpSpecConstantOp: result type, id, literal opcode, then ids
        return ins[2], [ins[1]] + list(ins[4:])
    return None, []


def rewrite(data: bytes) -> bytes:
    words = list(struct.unpack(f"<{len(data) // 4}I", data))
    insts = list(instructions(words))
    if not any(ins[0] & 0xFFFF == OP_FORWARD_POINTER for ins in insts):
        return data
    start = next((k for k, ins in enumerate(insts) if (ins[0] & 0xFFFF) in TYPE_DEPS or (ins[0] & 0xFFFF) == OP_FORWARD_POINTER), None)
    end = next(k for k, ins in enumerate(insts) if ins[0] & 0xFFFF == OP_FUNCTION) if any(ins[0] & 0xFFFF == OP_FUNCTION for ins in insts) else len(insts)
    section = [ins for ins in insts[start:end] if ins[0] & 0xFFFF not in (OP_FORWARD_POINTER, OP_LINE, OP_NO_LINE)]
    defined = {}
    for k, ins in enumerate(section):
        rid, _ = defines_and_deps(ins)
        if rid is None:
            return data  # something this script doesn't understand: leave the module alone
        defined[rid] = k
    deps = []
    for ins in section:
        _, d = defines_and_deps(ins)
        deps.append({defined[x] for x in d if x in defined})
    # Stable topological order: always emit the earliest instruction whose dependencies are all emitted.
    waiting = [len(d) for d in deps]
    users = [[] for _ in section]
    for k, d in enumerate(deps):
        for j in d:
            users[j].append(k)
    ready = [k for k, w in enumerate(waiting) if w == 0]
    heapq.heapify(ready)
    order = []
    while ready:
        k = heapq.heappop(ready)
        order.append(k)
        for u in users[k]:
            waiting[u] -= 1
            if waiting[u] == 0:
                heapq.heappush(ready, u)
    if len(order) != len(section):
        return data  # recursive types: the forward pointer is needed
    out = insts[:start] + [section[k] for k in order] + insts[end:]
    flat = words[:5] + [w for ins in out for w in ins]
    return struct.pack(f"<{len(flat)}I", *flat)


if __name__ == "__main__":
    path = sys.argv[1]
    with open(path, "rb") as f:
        data = f.read()
    out = rewrite(data)
    if out != data:
        with open(path, "wb") as f:
            f.write(out)
    elif any(ins[0] & 0xFFFF == OP_FORWARD_POINTER for ins in instructions(list(struct.unpack(f"<{len(data) // 4}I", data)))):
        print(f"{path}: kept its forward pointers (recursive or unrecognised types); Intel GPUs may fail to compile it")
