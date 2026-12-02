SECTIONS
{
.dram0.data :
{
    *(.got.plt)
} > dram0_0_seg
}
INSERT AFTER .data;