/* Core shim code lives in padding inside the kernel's __TEXT (executable),
 * data after the kernel image, and larger drivers in the __text of the
 * unused prelinked AppleVXE380 kext (its personalities are disabled). */
SECTIONS {
	.text TEXT_BASE : { *(EXCLUDE_FILE(*libgcc.a) .text*) *(EXCLUDE_FILE(*libgcc.a) .rodata*) }
	.drv DRV_BASE : { *(.drv.text*) *(.drv.rodata*) *libgcc.a:*(.text* .rodata*) }
	.data DATA_BASE : { *(.data*) *(.drv.data*) *(.bss*) *(.drv.bss*) *(COMMON) }
	/DISCARD/ : { *(.ARM.exidx*) *(.ARM.attributes) *(.comment) }
}
