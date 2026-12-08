


OUTPUT_ARCH(riscv)
ENTRY(_start)

MEMORY
{
   /* 128MB 用户页池 + 4MB 页表池都放在 .bss，给足链接区空间 */
   ram   (wxa!ri) : ORIGIN = 0x80200000, LENGTH = 0x20000000
}




SECTIONS
{
    .text :
    {
       	PROVIDE(_text_start = .);
        *(.text.entry)
        *(.text .text.*)
   	    PROVIDE(_text_end = .);
        _text = .;
    }>ram

   .rodata : {
   	    PROVIDE(_rodata_start = .);
   	    *(.rodata .rodata.*)
   	    PROVIDE(_rodata_end = .);
   } >ram

   .data : {
        . = ALIGN(4096);
        PROVIDE(_data_start = .);
        *(.sdata .sdata.*)
        *(.data .data.*)
        PROVIDE(_data_end = .);
   } >ram

   .bss :{
        PROVIDE(_bss_start = .);
        *(.bss.stack)
        *(.sbss .sbss.*)
        *(.bss .bss.*)
        PROVIDE(_bss_end = .);
   } >ram

   PROVIDE(_memory_start = ORIGIN(ram));
   PROVIDE(_memory_end = ORIGIN(ram) + LENGTH(ram));

   PROVIDE(_heap_start = _bss_end);
   PROVIDE(_heap_size = _memory_end - _heap_start);

}
