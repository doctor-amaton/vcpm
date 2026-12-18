extern "C" int api_helper(int x) { return x * 2; }
extern "C" int api_init(void) { return api_helper(21); }
extern "C" int api_deinit(void) { return 0; }
