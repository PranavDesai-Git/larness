import std;
import config;
import sys;
import json;
import llama_wrap;
import undo;
import search;
import memory;
import probe;
import shell;

int main() {
    const auto env = probe::gather();
    std::println("larness modules linked ok | distro={} | cwd={}", env.distro, env.cwd);
    return 0;
}
