#include "cliseek.hpp"
#include <sys/ioctl.h>
#include <unistd.h>

// Only the integration-test executable accepts a loopback port and a fake sudo.
int main(int argc, char** argv) {
    if (argc != 3 || setsid() < 0 || ioctl(STDIN_FILENO, TIOCSCTTY, 0)) return 2;
    return cli::start(std::string("http://127.0.0.1:") + argv[1], argv[2]);
}
