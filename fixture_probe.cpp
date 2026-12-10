#include <algorithm>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

std::vector<std::string> columns(const std::string& line) {
    std::vector<std::string> values;
    std::string value;
    bool quoted = false;
    for (std::size_t i = 0; i < line.size(); ++i) {
        const auto c = line[i];
        if (c == '"') {
            if (quoted && i + 1 < line.size() && line[i + 1] == '"') {
                value.push_back(c);
                ++i;
            } else {
                quoted = !quoted;
            }
        } else if (c == ',' && !quoted) {
            values.push_back(value);
            value.clear();
        } else if (c != '\r') {
            value.push_back(c);
        }
    }
    if (quoted) {
        throw std::runtime_error("unfinished CSV field");
    }
    values.push_back(value);
    return values;
}

struct Summary {
    std::size_t count = 0;
    double lo = std::numeric_limits<double>::infinity();
    double hi = -std::numeric_limits<double>::infinity();
    long double sum = 0;
    long double squares = 0;

    void read(const std::string& value) {
        std::size_t consumed = 0;
        double number;
        try {
            number = std::stod(value, &consumed);
        } catch (const std::invalid_argument&) {
            return;
        }
        if (consumed != value.size()) {
            return;
        }
        if (!std::isfinite(number)) {
            throw std::runtime_error("nonfinite CSV value");
        }
        ++count;
        lo = std::min(lo, number);
        hi = std::max(hi, number);
        sum += number;
        squares += static_cast<long double>(number) * number;
    }
};

int main(int argc, char** argv) {
    try {
        if (argc != 2) {
            throw std::runtime_error("expected one reference CSV");
        }
        std::ifstream input(argv[1]);
        std::string line;
        if (!std::getline(input, line)) {
            throw std::runtime_error("missing CSV header");
        }
        const auto header = columns(line);
        std::vector<Summary> stats(header.size());
        std::size_t rows = 0;
        while (std::getline(input, line)) {
            if (line.empty() || line == "\r") {
                continue;
            }
            const auto row = columns(line);
            if (row.size() != header.size()) {
                throw std::runtime_error("CSV row width differs from header");
            }
            for (std::size_t index = 0; index < row.size(); ++index) {
                stats[index].read(row[index]);
            }
            ++rows;
        }
        if (rows == 0) {
            throw std::runtime_error("CSV contains no measurements");
        }
        std::cout << "records=" << rows << '\n' << std::setprecision(10);
        for (std::size_t index = 0; index < header.size(); ++index) {
            const auto& item = stats[index];
            if (item.count == rows) {
                std::cout << header[index] << " min=" << item.lo << " max=" << item.hi
                          << " mean=" << item.sum / rows << " rms=" << std::sqrt(item.squares / rows) << '\n';
            }
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 2;
    }
}
