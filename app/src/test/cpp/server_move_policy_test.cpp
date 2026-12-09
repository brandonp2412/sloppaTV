#include "server_move_policy.hpp"

#include <cassert>

int main() {
    assert(serverMoveRejection("https://old", "id", "https://new", "id").empty());
    assert(serverMoveRejection("https://old", "", "https://new", "id").empty());
    assert(serverMoveRejection("https://old", "id", "", "") == "NO JELLYFIN SERVER AT THAT ADDRESS");
    assert(serverMoveRejection("https://old", "id", "https://new", "other") == "THAT IS A DIFFERENT SERVER");
    assert(serverMoveRejection("https://old", "", "http://new", "id") == "USE AN HTTPS ADDRESS");
    assert(serverMoveRejection("http://old", "", "http://new", "id").empty());
    assert(sameUserId("a312ecdf-38f0-4f56-b94b-36252ebb2c55", "A312ECDF38F04F56B94B36252EBB2C55"));
    assert(!sameUserId("a312", "a313"));
    assert(!sameUserId("", ""));
    return 0;
}
