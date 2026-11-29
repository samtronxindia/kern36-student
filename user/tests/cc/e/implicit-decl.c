int puts2(const char *s);
int main(void) { return 0; }
int other(void) { return puts3("x"); }
int puts3(const char *s) { return s[0]; }
