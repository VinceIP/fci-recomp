/* Driver for test_predator_import_dirs_c.py: runs the start-up import with the save folder given as argv[1]. */
#include <stdio.h>

const char *fci_save_dir;
void fci_predator_import(void);

int main(int argc, char **argv)
{
    if (argc < 2)
        return 0; /* cc_helper's own no-argument run */
    fci_save_dir = argv[1];
    fci_predator_import();
    return 0;
}
