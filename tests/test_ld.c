void test_ld_macho(void);
void test_ld_elf(void);
void test_ld_dead_strip(void);

int main(void) {
    test_ld_macho();
    test_ld_elf();
    test_ld_dead_strip();
    return 0;
}
