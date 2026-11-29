/* linker features, part 2 */
int shared_counter;
int big_common[2000];
int counter2 = 40;
int hook(void) { return 2; }                         /* strong: wins over the weak one */
__attribute__((constructor)) static void ctor2(void) { counter2 += 2; }
int bump(void) { shared_counter++; counter2++; return big_common[0]; }
