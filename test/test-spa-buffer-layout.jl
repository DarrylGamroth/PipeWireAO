# SPDX-License-Identifier: MIT
# Optional LP64 layout check alongside test-spa-buffer-layout.c.
# Use only isbits types here. Generated bindings are checked in PipeWireAO.jl.

function check_layout(name, T, bytes, offsets)
    @assert isbitstype(T)
    @assert sizeof(T) == bytes
    @assert Base.datatype_alignment(T) == 8
    actual = ntuple(i -> Int(fieldoffset(T, i)), fieldcount(T))
    @assert actual == offsets
    println(join((name, sizeof(T), Base.datatype_alignment(T), actual...), ' '))
end

@assert sizeof(Ptr{Cvoid}) == 8
check_layout("spa_chunk", Tuple{UInt64, UInt64, Int64, Int32, UInt32}, 32, (0, 8, 16, 24, 28))
check_layout("spa_data",
    Tuple{UInt32, UInt32, Int64, UInt64, UInt64, Ptr{Cvoid}, Ptr{Cvoid}},
    48, (0, 4, 8, 16, 24, 32, 40))
check_layout("spa_buffer", Tuple{UInt32, UInt32, Ptr{Cvoid}, Ptr{Cvoid}}, 24, (0, 4, 8, 16))
check_layout("spa_io_memory", Tuple{Int32, UInt64, Ptr{Cvoid}}, 24, (0, 8, 16))
check_layout("spa_io_range", NTuple{3, UInt64}, 24, (0, 8, 16))
check_layout("spa_buffer_alloc_info",
    Tuple{UInt32, UInt32, UInt32, UInt32, Ptr{Cvoid}, Ptr{Cvoid}, Ptr{Cvoid},
        UInt64, UInt64, UInt64, UInt64, UInt64},
    80, (0, 4, 8, 12, 16, 24, 32, 40, 48, 56, 64, 72))
