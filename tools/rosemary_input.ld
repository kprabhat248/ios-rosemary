SECTIONS
{
  . = 0xfffffe00074e8860;
  .text : {
    *(.text.rosemary_input_init)
    *(.text*)
    *(.rodata*)
  }
}
