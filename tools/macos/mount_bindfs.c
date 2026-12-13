extern int strcmp(const char *left, const char *right);
extern int mount(const char *type, const char *path, int flags, void *data);

enum { MNT_RDONLY = 1, MNT_UPDATE = 0x10000, EX_USAGE = 64, EX_OSERR = 71 };

int main(int argc, char **argv) {
    if (argc < 3 || strcmp(argv[argc - 1], "/") != 0 ||
        strcmp(argv[argc - 2], "system-directory") != 0) {
        return EX_USAGE;
    }

    int flags = 0;
    for (int i = 1; i < argc - 2; i += 2) {
        if (strcmp(argv[i], "-o") != 0 || i + 1 >= argc - 2) {
            return EX_USAGE;
        }
        const char *option = argv[i + 1];
        if (strcmp(option, "update") == 0) {
            flags |= MNT_UPDATE;
        } else if (strcmp(option, "ro") == 0) {
            flags |= MNT_RDONLY;
        } else if (strcmp(option, "rw") == 0) {
            flags &= ~MNT_RDONLY;
        } else {
            return EX_USAGE;
        }
    }
    if ((flags & MNT_UPDATE) == 0) {
        return EX_USAGE;
    }
    const char *source = argv[argc - 2];
    return mount("bindfs", "/", flags, &source) == 0 ? 0 : EX_OSERR;
}
