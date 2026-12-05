#pragma once

namespace demo {

class Map {
public:
    // kb-anchor: demo.map.find
    const int* find(int key) const {
        return key < size_ ? &data_[key] : nullptr;
    }

    // kb-anchor: demo.map.insert
    void insert(int key, int value);

    // kb: versioned-kv
    void branch();

private:
    int data_[16]{};
    int size_{};
};

}
