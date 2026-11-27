"""Assemble the single-invocation native compute pointer-table writer.

A uniform block at binding 1 holds two uints at offsets 0 and 4. A storage
buffer at binding 2 receives the words at the same offsets.
"""
from make_dlaa_mask import Asm, string
from make_pool_restore_probe import header


def assemble():
    asm = Asm()
    main, void, fn, u32 = (asm.id() for _ in range(4))
    source, table, source_block, table_block = (asm.id() for _ in range(4))
    source_ptr, table_ptr, word_ptr, zero, one, label = (asm.id() for _ in range(6))

    asm.op("cap", 17, 1)  # Shader
    asm.op("mem", 14, 0, 1)  # Logical GLSL450
    asm.op("entry", 15, 5, main, *string("main"))
    asm.op("exec", 16, main, 17, 1, 1, 1)
    for variable, block, binding, decoration in ((source, source_block, 1, 2), (table, table_block, 2, 3)):
        asm.op("dec", 71, variable, 34, 0)  # DescriptorSet
        asm.op("dec", 71, variable, 33, binding)
        asm.op("dec", 71, block, decoration)  # Block / BufferBlock
        asm.op("dec", 72, block, 0, 35, 0)  # Offset
        asm.op("dec", 72, block, 1, 35, 4)

    asm.op("types", 19, void)
    asm.op("types", 33, fn, void)
    asm.op("types", 21, u32, 32, 0)
    for ptr, block in ((source_ptr, source_block), (table_ptr, table_block)):
        asm.op("types", 30, block, u32, u32)
        asm.op("types", 32, ptr, 2, block)
    asm.op("types", 32, word_ptr, 2, u32)
    asm.op("types", 43, u32, zero, 0)
    asm.op("types", 43, u32, one, 1)
    asm.op("types", 59, source_ptr, source, 2)
    asm.op("types", 59, table_ptr, table, 2)

    asm.op("func", 54, void, main, 0, fn)
    asm.op("func", 248, label)
    for index in (zero, one):
        read, value, write = (asm.id() for _ in range(3))
        asm.op("func", 65, word_ptr, read, source, index)
        asm.op("func", 61, u32, value, read)
        asm.op("func", 65, word_ptr, write, table, index)
        asm.op("func", 62, write, value)
    asm.op("func", 253)
    asm.op("func", 56)
    return asm.words()


HEADER = header(assemble(), "device_pointer_write_probe", "make_device_pointer_write_probe.py")
