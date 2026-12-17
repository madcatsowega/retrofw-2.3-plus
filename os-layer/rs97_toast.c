#include <stdio.h>
#include "rs97_resume.h"

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "Usage: rs97-toast \"Message\"\n");
		return 1;
	}
	rs97_toast(argv[1]);
	return 0;
}
