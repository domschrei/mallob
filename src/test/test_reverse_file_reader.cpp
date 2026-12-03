
#include <assert.h>
#include <fstream>
#include <string>

#include "util/reverse_file_reader.hpp"

static std::string reverseRead(const std::string& filename) {
    ReverseFileReader reader(filename);
    std::string result;
    char c;
    while (reader.next(c)) result += c;
    return result;
}

void testReverseIsForwardReversed() {
    const std::string filename = "test_reverse_file_reader_tmp.txt";
    const std::string content = "Hello, World! 123";
    {
        std::ofstream out(filename, std::ios::binary);
        out << content;
    }

    ReverseFileReader reader(filename);
    assert(reader.valid());
    assert(!reader.done());

    std::string reversed = reverseRead(filename);
    std::string expected(content.rbegin(), content.rend());
    assert(reversed == expected);

    remove(filename.c_str());
}

void testEmptyFile() {
    const std::string filename = "test_reverse_file_reader_empty_tmp.txt";
    { std::ofstream out(filename, std::ios::binary); }

    ReverseFileReader reader(filename);
    assert(reader.valid());
    assert(reader.done());

    char c;
    assert(!reader.next(c));

    remove(filename.c_str());
}

void testNonexistentFile() {
    ReverseFileReader reader("test_reverse_file_reader_nonexistent_xyz.txt");
    assert(!reader.valid());
}

void testLargeFile() {
    // File larger than the internal read buffer (65536 bytes) exercises multi-chunk reads.
    const std::string filename = "test_reverse_file_reader_large_tmp.txt";
    std::string content(100000, 'a');
    for (size_t i = 0; i < content.size(); i++) content[i] = 'a' + (char)(i % 26);
    {
        std::ofstream out(filename, std::ios::binary);
        out << content;
    }

    std::string reversed = reverseRead(filename);
    std::string expected(content.rbegin(), content.rend());
    assert(reversed == expected);

    remove(filename.c_str());
}

int main() {
    testReverseIsForwardReversed();
    testEmptyFile();
    testNonexistentFile();
    testLargeFile();
}
