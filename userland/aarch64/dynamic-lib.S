.section .text, "ax"
.global avory_probe_value
.type avory_probe_value, %function
avory_probe_value:
    mov x0, #0xabcd
    ret
.size avory_probe_value, . - avory_probe_value

.section .note.GNU-stack, "", @progbits
