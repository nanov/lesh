/* A process for ui_background_names_tests.cpp: it does nothing, for two minutes at
 * most. A copy of /bin/sleep is killed at once on macOS. */
#include <unistd.h>

int main(void) {
	alarm(120);
	pause();
	return 0;
}
