#include <iostream>
#include <mutex>
#include <thread>
#include <chrono>
#include <string>
#include <atomic>

class ConsolePrint {
public:
    ConsolePrint(int lines) : lines_(lines) {
        // Print placeholder lines and leave cursor on the line after them
        for (int i = 0; i < lines_; ++i) std::cout << "\n";
        std::cout << std::flush;
    }

    // Update the given 0-based line with new text
    void Update(int line, const std::string& text) {
        std::lock_guard<std::mutex> lock(mu_);

        // Move cursor up from the "bottom" by (lines_ - line) lines to target
        std::cout << "\x1b[" << (lines_ - line) << "A"; // cursor up
        std::cout << "\x1b[2K\r" << text << std::flush; // clear line + write

        // Move cursor back down to the "bottom"
        std::cout << "\x1b[" << (lines_ - line) << "B" << std::flush;
    }

    // Call once at the end to put the cursor after the block
    void Finish() {
        std::lock_guard<std::mutex> lock(mu_);
        // Ensure we�re at the bottom and add a newline after the reserved area
        std::cout << "\r" << std::flush;
    }

private:
    int lines_;
    std::mutex mu_;
};
