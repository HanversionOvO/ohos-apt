#ifndef APT_OHOS_WRAP_H
#define APT_OHOS_WRAP_H

/*
 * Native C wrappers invoked via shebang:
 *   #!/<root>/usr/libexec/apt-ohos ld-wrap
 *   real=/usr/bin/aarch64-linux-gnu-ld.bfd.apt-ohos-real
 *
 *   #!/<root>/usr/libexec/apt-ohos strip-wrap
 *   real=/usr/bin/aarch64-linux-gnu-strip.apt-ohos-real
 *
 * argc/argv are the arguments AFTER the subcommand ("ld-wrap" / "strip-wrap"),
 * so argv[0] is the wrapper script path supplied by the kernel and argv[1..]
 * are the original tool arguments.
 */
int cmd_ld_wrap(const char *root, int argc, char **argv);
int cmd_strip_wrap(const char *root, int argc, char **argv);

#endif /* APT_OHOS_WRAP_H */
