
#pragma once

#include "app/sat/proof/trusted/trusted_utils.hpp"
#include "data/serializable.hpp"
#include "util/logger.hpp"
#include "util/string_utils.hpp"

struct Witness : public Serializable {
    int cidx = 0;
    int result = 0;
    char data[SIG_SIZE_BYTES];
    std::vector<int> asmpt;

    bool valid() const {return cidx != 0 || result != 0;}
    virtual std::vector<uint8_t> serialize() const {
        std::vector<uint8_t> out(sizeof(int)*2 + SIG_SIZE_BYTES + sizeof(int)*asmpt.size());
        int i = 0, n;
        n = sizeof(int); memcpy(out.data()+i, &cidx, n); i += n;
        n = sizeof(int); memcpy(out.data()+i, &result, n); i += n;
        n = SIG_SIZE_BYTES; memcpy(out.data()+i, data, n); i += n;
        n = sizeof(int)*asmpt.size(); memcpy(out.data()+i, asmpt.data(), n); i += n;
        return out;
    }
    virtual Serializable& deserialize(const std::vector<uint8_t>& in) {
        int i = 0, n;
        n = sizeof(int); memcpy(&cidx, in.data()+i, n); i += n;
        n = sizeof(int); memcpy(&result, in.data()+i, n); i += n;
        n = SIG_SIZE_BYTES; memcpy(data, in.data()+i, n); i += n;
        int remainingBytes = in.size() - i;
        int asmptSize = remainingBytes / sizeof(int);
        asmpt.resize(asmptSize);
        n = remainingBytes; memcpy(asmpt.data(), in.data()+i, n); i += n;
        assert(i == in.size());
        return *this;
    }

    std::string toStr() const {
        return std::to_string(cidx) + " " + std::to_string(result) + " "
            + Logger::dataToHexStr((const uint8_t*) data, SIG_SIZE_BYTES)
            + " " + StringUtils::getSummary(asmpt, INT32_MAX);
    }

    void appendToSolutionVector(std::vector<int>& sol) const {
        auto wPacked = serialize();
        sol.push_back(INT32_MAX);
        sol.insert(sol.end(), (int*) wPacked.data(), (int*) (wPacked.data()+wPacked.size()));
        sol.push_back(wPacked.size());
        sol.push_back(INT32_MAX);
    }

    // Read the witness appended to the solution vector (if any) without modifying the vector.
    // If a witness is found and sizeWithoutWitness is provided, it is set to the size
    // the solution vector has without the witness.
    static Witness readWitnessFromSolutionVector(const std::vector<int>& sol, size_t* sizeWithoutWitness = nullptr) {
        Witness w;
        // Layout: ... INT32_MAX <packed witness> <packed size in bytes> INT32_MAX
        if (sol.size() < 2 || sol.back() != INT32_MAX) return w;
        int packedWitnessSizeBytes = sol[sol.size()-2];
        size_t packedWitnessSizeInts = packedWitnessSizeBytes / sizeof(int);
        assert(sol.size() >= 3 + packedWitnessSizeInts);
        size_t solBeginWitness = sol.size() - 2 - packedWitnessSizeInts;
        assert(sol[solBeginWitness-1] == INT32_MAX);
        std::vector<uint8_t> packed(
            (const uint8_t*) (sol.data()+solBeginWitness),
            (const uint8_t*) (sol.data()+solBeginWitness+packedWitnessSizeInts)
        );
        w.deserialize(packed);
        if (sizeWithoutWitness) *sizeWithoutWitness = solBeginWitness - 1; // also omit INT32_MAX before witness
        return w;
    }
    // Read the witness appended to the solution vector (if any) and remove it from the vector.
    static Witness extractWitnessFromSolutionVector(std::vector<int>& sol) {
        size_t sizeWithoutWitness = sol.size();
        Witness w = readWitnessFromSolutionVector(sol, &sizeWithoutWitness);
        sol.resize(sizeWithoutWitness);
        return w;
    }
};
