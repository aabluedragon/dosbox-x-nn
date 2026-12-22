
/* Tool for Mac OS X builds to patch .dylib files so they always load relative
   to the main executable. This was once done using XCode tool install_name_tool
   but that tool succumbed to a debilitating neurotic break due to excess worrying
   over whether or not a __LINKEDIT segment is completely occupied by link edit
   data. So to continue enabling Mac OS releases, we now use this tool which does
   the one thing we need it to do: Change .dylib references in MachO binaries
   from absolute paths to @executable_path@ relative references so they can be
   bundled in the DOSBox-X app bundle without requiring the user to install any
   additional software. */

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <stdio.h>
#include <fcntl.h>

#include <mach-o/loader.h> /* Apple headers */

#include <string>

std::string arch_prefix = "arm64";

using namespace std;

bool str_startswith(const char *str,const char *starts) {
    const size_t l = strlen(starts);
    return strncmp(str,starts,l) == 0;
}

/* replace /opt/homebrew/lib/libsomething.dylib with @executable_path/libsomething.dylib */
string dylib_replace_usual(string path) {
    const char *s = path.c_str();
    const char *fn = strrchr(s,'/');

    if (fn != NULL)
        fn++;
    else
        fn = s;

    if (str_startswith(s,"/opt/homebrew/"))
        return string("@executable_path/") + arch_prefix + "/" + fn;
    if (str_startswith(s,"/usr/local/Homebrew/"))
        return string("@executable_path/") + arch_prefix + "/" + fn;
    if (str_startswith(s,"/usr/local/lib/"))
        return string("@executable_path/") + arch_prefix + "/" + fn;
    if (str_startswith(s,"/usr/local/opt/"))
        return string("@executable_path/") + arch_prefix + "/" + fn;
    if (str_startswith(s,"/usr/local/Cellar/"))
        return string("@executable_path/") + arch_prefix + "/" + fn;
    if (str_startswith(s,"/opt/local/")) /* MacPorts (the Intel CI build): without this the bundle only starts where MacPorts is installed */
        return string("@executable_path/") + arch_prefix + "/" + fn;

    if (str_startswith(s,"@loader_path/")) { /* often in Brew followed by ../../.. etc */
        s = fn;
        while (!strncmp(s,"../",3)) s += 3;
        printf("'%s' = '%s'\n",path.c_str(),s);
        return string("@executable_path/") + arch_prefix + "/" + s;
    }

    if (str_startswith(s,"@rpath/"))
        return string("@executable_path/") + arch_prefix + "/" + fn;

    return path;
}

/* A library can also name the libraries next to it from where it is itself, @loader_path/libsomething.dylib, which
   is shorter than any absolute path: the second try for a library whose header has no room for the usual form
   (librsvg from MacPorts, a Rust library linked without -headerpad_max_install_names). */
static bool short_refs = false;

string dylib_replace(string path) {
    const string r = dylib_replace_usual(path);
    const string usual = string("@executable_path/") + arch_prefix + "/";

    if (short_refs && r != path && r.compare(0,usual.length(),usual) == 0)
        return string("@loader_path/") + r.substr(usual.length());

    return r;
}

string get_macho_lcstr(union lc_str str,const uint8_t *base,const uint8_t *fence) {
    string r;

    if (str.offset <= (uint32_t)(fence-base)) {
        base += str.offset;
        assert(base <= fence);

        while (base < fence && *base != 0)
            r += *base++;
    }

    return r;
}

/* Returns 3 when a library's header has no room for the usual references (and nothing was changed). */
static int patch(const char *path) {
    string fpath;
    string tpath;
    struct stat st;
    size_t src_mmap_sz;
    const uint8_t *src_mmap;
    const uint8_t *src_mmap_fence;
    const uint8_t *src_scan;
    uint8_t tmp[4096];
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    int src_bits;
    int src_fd;
    int tmp_fd;

    off_t sizeofcmds_ofs;
    off_t endofheader;

    fpath = path;
    if (lstat(fpath.c_str(),&st) != 0) {
        fprintf(stderr,"Cannot stat %s\n",fpath.c_str());
        return 1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr,"%s is not a file\n",fpath.c_str());
        return 1;
    }

    if ((src_fd=open(fpath.c_str(),O_RDONLY)) < 0) {
        fprintf(stderr,"Cannot open %s\n",fpath.c_str());
        return 1;
    }

    tpath = fpath + ".tmp";
    if ((tmp_fd=open(tpath.c_str(),O_WRONLY|O_CREAT|O_TRUNC,0600)) < 0) {
        fprintf(stderr,"Cannot open temporary file\n");
        return 1;
    }

    if (st.st_size < 1024) {
        fprintf(stderr,"%s is too small\n",fpath.c_str());
        return 1;
    }
    if (st.st_size > (512*1024*1024)) { // If your dylibs are that large you have a bloat problem
        fprintf(stderr,"%s is too large\n",fpath.c_str());
        return 1;
    }
    src_mmap_sz = (size_t)((st.st_size + 0xFFFll) & ~0xFFFll); /* round up */

    if ((src_mmap=(const uint8_t*)mmap(NULL,src_mmap_sz,PROT_READ,MAP_SHARED,src_fd,0)) == MAP_FAILED) {
        fprintf(stderr,"Failed to mmap %s\n",fpath.c_str());
        return 1;
    }
    src_mmap_fence = src_mmap + st.st_size;
    src_scan = src_mmap;

    if (*((uint32_t*)src_scan) == MH_MAGIC) {
        src_bits = 32;
        fprintf(stderr,"%s: 32-bit Mach-O patching not yet supported\n",fpath.c_str());
        return 1;
    }
    else if (*((uint32_t*)src_scan) == MH_MAGIC_64) {
        const mach_header_64 *hdr = (const mach_header_64*)src_scan;
        src_scan += sizeof(mach_header_64);
        assert(src_scan <= src_mmap_fence);

        src_bits = 64;
        cputype = hdr->cputype;
        cpusubtype = hdr->cpusubtype;
        filetype = hdr->filetype;
        ncmds = hdr->ncmds;
        sizeofcmds = hdr->sizeofcmds;
        flags = hdr->flags;

        sizeofcmds_ofs = (off_t)offsetof(const mach_header_64,sizeofcmds);
        endofheader = (off_t)sizeof(*hdr);

        if (write(tmp_fd,hdr,sizeof(*hdr)) != sizeof(*hdr)) return 2;
    }
    else {
        fprintf(stderr,"%s: Unknown signature\n",fpath.c_str());
        return 1;
    }

#if 0
    fprintf(stderr,"Mach-O header:\n");
    fprintf(stderr,"    cputype:        0x%08lx\n",(unsigned long)cputype);
    fprintf(stderr,"    cpusubtype:     0x%08lx\n",(unsigned long)cpusubtype);
    fprintf(stderr,"    filetype:       0x%08lx\n",(unsigned long)filetype);
    fprintf(stderr,"    ncmds:          %lu\n",(unsigned long)ncmds);
    fprintf(stderr,"    sizeofcmds:     %lu\n",(unsigned long)sizeofcmds);
    fprintf(stderr,"    flags:          0x%08lx\n",(unsigned long)flags);
#endif

    if (!(filetype == MH_EXECUTE || filetype == MH_DYLIB)) {
        fprintf(stderr,"This tool is intended for use with executables or dylib files\n");
        return 1;
    }

    printf("Replacing dylib references in: %s\n",fpath.c_str());

    /* The lowest file offset that holds something other than the header and the load commands: the load commands
       may grow up to there (see below). A segment that maps the header itself starts at file offset 0, so there
       it is its sections that tell. 0: not known. */
    uint64_t first_data = 0;

    /* read load commands */
    const uint8_t *load_cmd_fence = src_scan + sizeofcmds;
    while ((src_scan+8) <= load_cmd_fence) {
        const struct load_command *cmd = (const struct load_command*)src_scan;
        if (cmd->cmdsize < 8) {
            fprintf(stderr,"Load command with too-small size\n");
            return 1;
        }
        if (cmd->cmdsize > sizeofcmds) {
            fprintf(stderr,"Load command with excessive size\n");
            return 1;
        }
        src_scan += cmd->cmdsize;
        if (src_scan > load_cmd_fence) {
            fprintf(stderr,"Load command exceeds sizeofcmds\n");
            return 1;
        }

        if ((src_bits == 32 && (cmd->cmdsize & 3) != 0) ||
            (src_bits == 64 && (cmd->cmdsize & 7) != 0)) {
            fprintf(stderr,"Load command size does not meet Apple alignment requirements\n");
            return 1;
        }

#if 0
        fprintf(stderr,"Load command:\n");
        fprintf(stderr,"    cmd:         0x%08lx\n",(unsigned long)cmd->cmd);
        fprintf(stderr,"    cmdsize:     %lu\n",(unsigned long)cmd->cmdsize);
#endif

        if (cmd->cmd == LC_SEGMENT_64 && cmd->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *seg = (const struct segment_command_64*)cmd;
            const struct section_64 *sect = (const struct section_64*)(seg + 1);
            const uint32_t fits = (uint32_t)((cmd->cmdsize - sizeof(*seg)) / sizeof(*sect));

            for (uint32_t i=0;i < seg->nsects && i < fits;i++) { /* (zero-fill sections have no file offset) */
                if (sect[i].offset != 0 && sect[i].size != 0 && (first_data == 0 || sect[i].offset < first_data))
                    first_data = sect[i].offset;
            }
            if (seg->fileoff != 0 && seg->filesize != 0 && (first_data == 0 || seg->fileoff < first_data))
                first_data = seg->fileoff;
        }

        if (cmd->cmd == LC_ID_DYLIB || cmd->cmd == LC_LOAD_DYLIB || cmd->cmd == LC_LOAD_WEAK_DYLIB || cmd->cmd == LC_REEXPORT_DYLIB) {
            const struct dylib_command *dycmd = (const struct dylib_command*)cmd;
            if (cmd->cmdsize < sizeof(*dycmd)) continue;

#if 0
            switch (cmd->cmd) {
                case LC_ID_DYLIB:           fprintf(stderr,"    LC_ID_DYLIB:\n"); break;
                case LC_LOAD_DYLIB:         fprintf(stderr,"    LC_LOAD_DYLIB:\n"); break;
                case LC_LOAD_WEAK_DYLIB:    fprintf(stderr,"    LC_LOAD_WEAK_DYLIB:\n"); break;
                case LC_REEXPORT_DYLIB:     fprintf(stderr,"    LC_REEXPORT_DYLIB:\n"); break;
                default:                    abort(); break;
            }
#endif

            string name = get_macho_lcstr(dycmd->dylib.name,(const uint8_t*)cmd,(const uint8_t*)src_scan);

#if 0
            fprintf(stderr,"        name:                   %s\n",name.c_str());
            fprintf(stderr,"        timestamp:              %lu\n",(unsigned long)dycmd->dylib.timestamp);
            fprintf(stderr,"        current_version:        0x%08lx\n",(unsigned long)dycmd->dylib.current_version);
            fprintf(stderr,"        compatibility_version:  0x%08lx\n",(unsigned long)dycmd->dylib.compatibility_version);
#endif

            string newname = dylib_replace(name);

            /* construct a new entry with a possibly altered path */
            {
                uint8_t *w = tmp;

                struct dylib_command *ncmd = (struct dylib_command*)w;
                w += sizeof(*ncmd);

                ncmd->cmd = cmd->cmd;
                ncmd->dylib = dycmd->dylib;
                ncmd->dylib.name.offset = (uint32_t)(w - tmp);

                if (!newname.empty()) {
                    memcpy(w,newname.c_str(),newname.length());
                    w += newname.length();
                    *w++ = 0;
                }

                ncmd->cmdsize = (uint32_t)(w - tmp);

                /* padding */
                if (src_bits == 64) {
                    while ((ncmd->cmdsize & 7) != 0) {
                        *w++ = 0;
                        ncmd->cmdsize = (uint32_t)(w - tmp);
                    }
                }

                if (write(tmp_fd,(void*)tmp,(size_t)(w - tmp)) != (size_t)(w - tmp)) return 2;
            }
        }
        else {
            /* copy as-is */
            if (write(tmp_fd,(void*)cmd,cmd->cmdsize) != cmd->cmdsize) return 2;
        }
    }

    /* update size of commands */
    {
        off_t eoc = lseek(tmp_fd,0,SEEK_CUR);
        uint32_t sz = (uint32_t)(eoc - endofheader);
        lseek(tmp_fd,sizeofcmds_ofs,SEEK_SET);
        if (write(tmp_fd,&sz,4) != 4) return 2;

        off_t pos = lseek(tmp_fd,0,SEEK_END);
        off_t tgt = (off_t)(src_scan - src_mmap);

        if (pos > tgt) {
            /* If it doesn't expand much there's a good chance it just goes a bit more into the empty space
               before the first sector or section. As segments are page aligned there should be enough to do
               this so long as we're not expanding it too far! Note that it is necessary to scan the sections
               because some declare segments that start at file offset zero but the sections do not.

               TODO: It really would be a good idea to scan the segment load commands and the sections within
                     and error out if the newly written dylib commands really do extend into valid segment data.
                     At some point, this code should support arbitrary expansion by adjusting segment file offsets
                     farther out if necessary. */
            uint64_t add = uint64_t(pos - tgt);

            fprintf(stderr,"Modification expanded load command list by %llu bytes.\n",(unsigned long long)add);

            /* The room is known from the segments: use all of it and no more. MacPorts' paths are shorter than
               what replaces them, and its libavformat names 40 other libraries (368 bytes more). Where it is not
               known, stay with the 256 bytes that always went. */
            if (first_data != 0 ? ((uint64_t)pos > first_data) : (add > 256)) {
                munmap((void*)src_mmap,src_mmap_sz);
                close(tmp_fd);
                close(src_fd);
                unlink(tpath.c_str());

                /* (not for an executable: what it loads is in a folder below it) */
                if (filetype == MH_DYLIB && !short_refs)
                    return 3;

                fprintf(stderr,"%s: no room for %llu more bytes of load commands\n",fpath.c_str(),(unsigned long long)add);
                return 1;
            }

            tgt = pos;
            src_scan = src_mmap + size_t(pos);
            assert(src_scan <= src_mmap_fence);
        }

        const uint8_t zc = 0;

        while (pos < tgt) {
            if (write(tmp_fd,&zc,1) != 1) return 2;
            pos++;
        }
    }

    /* then copy the rest of the executable */
    if (src_scan < src_mmap_fence) {
        size_t rem = src_mmap_fence - src_scan;
        if (write(tmp_fd,src_scan,rem) != rem) return 2;
        src_scan += rem;
        assert(src_scan == src_mmap_fence);
    }

    munmap((void*)src_mmap,src_mmap_sz);
    fchmod(tmp_fd,0755);
    close(tmp_fd);
    close(src_fd);

    if (rename(tpath.c_str(),fpath.c_str()) < 0) {
        fprintf(stderr,"Failed to replace file\n");
        return 1;
    }

    return 0;
}

int main(int argc,char **argv) {
    if (argc < 2) {
        fprintf(stderr,"mach-o-matic <Mach-O executable or dylib>\n");
        return 1;
    }

    {
        char *x = getenv("ARCHPREF");
        if (x != NULL) arch_prefix = x;
    }

    int r = patch(argv[1]);

    if (r == 3) {
        fprintf(stderr,"%s: no room for the usual references, naming them from the library's own folder\n",argv[1]);
        short_refs = true;
        r = patch(argv[1]);
    }

    return r == 3 ? 1 : r;
}
