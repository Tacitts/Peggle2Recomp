#include "../../runtime/ps4/board_images.h"
#include <cassert>
#include <fstream>
#include <iterator>
#include <iostream>

int main(int argc, char** argv)
{
    using peggle2::ps4::CollectBoardImages;
    std::string id = "IMAGE_BOARD_SUPER_BALL", error;
    std::vector<uint8_t> bytes{uint8_t(id.size())};
    bytes.insert(bytes.end(), id.begin(), id.end());
    bytes.push_back('Z');
    std::set<std::string> result;
    assert(CollectBoardImages(bytes, result, error));
    assert(result.size() == 1 && result.count(id));
    bytes.pop_back();
    bytes.pop_back();
    assert(!CollectBoardImages(bytes, result, error));
    if (argc > 1)
    {
        std::ifstream input(argv[1], std::ios::binary);
        assert(input);
        result.clear();
        bytes.assign(std::istreambuf_iterator<char>(input), {});
        assert(CollectBoardImages(bytes, result, error));
        assert(result.count(id));
        std::cout << result.size() << " distinct board images\n";
    }
    std::cout << "PASS: bounded image names and truncated input\n";
}
