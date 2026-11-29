struct a { int x; }; struct b { int x; };
int main(void) { struct a v; struct b w = {1}; v = w; return v.x; }
