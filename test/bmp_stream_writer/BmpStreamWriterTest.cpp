#include <Print.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <vector>

#include "BmpStreamWriter.h"

int adjustPixel(const int gray) { return gray; }

namespace {

class VectorPrint final : public Print {
 public:
  size_t write(const uint8_t value) override {
    bytes.push_back(value);
    return 1;
  }

  std::vector<uint8_t> bytes;
};

uint32_t read32(const std::vector<uint8_t>& bytes, const size_t offset) {
  return bytes[offset] | static_cast<uint32_t>(bytes[offset + 1]) << 8 |
         static_cast<uint32_t>(bytes[offset + 2]) << 16 | static_cast<uint32_t>(bytes[offset + 3]) << 24;
}

TEST(BmpStreamWriter, WritesTwoBitTopDownBitmap) {
  VectorPrint output;
  BmpStreamWriter writer;
  ASSERT_TRUE(writer.begin(output, 2, 1, false));

  ASSERT_EQ(output.bytes.size(), 70);
  EXPECT_EQ(read32(output.bytes, 2), 74);
  EXPECT_EQ(read32(output.bytes, 10), 70);
  EXPECT_EQ(read32(output.bytes, 18), 2);
  EXPECT_EQ(read32(output.bytes, 22), UINT32_MAX);
  EXPECT_EQ(output.bytes[28], 2);
  EXPECT_EQ(output.bytes[58], 0x55);
  EXPECT_EQ(output.bytes[62], 0xAA);

  const uint8_t row[] = {0, 255};
  ASSERT_TRUE(writer.writeRow(row, 0));
  ASSERT_EQ(output.bytes.size(), 74);
  EXPECT_EQ(output.bytes[70], 0x30);
}

TEST(BmpStreamWriter, WritesOneBitTopDownBitmap) {
  VectorPrint output;
  BmpStreamWriter writer;
  ASSERT_TRUE(writer.begin(output, 2, 1, true));

  ASSERT_EQ(output.bytes.size(), 62);
  EXPECT_EQ(read32(output.bytes, 2), 66);
  EXPECT_EQ(read32(output.bytes, 10), 62);
  EXPECT_EQ(output.bytes[28], 1);

  const uint8_t row[] = {0, 255};
  ASSERT_TRUE(writer.writeRow(row, 0));
  ASSERT_EQ(output.bytes.size(), 66);
  EXPECT_EQ(output.bytes[62], 0x40);
}

TEST(BmpStreamWriter, AreaAveragesRowsBeforePacking) {
  VectorPrint output;
  BmpStreamWriter writer;
  ASSERT_TRUE(writer.begin(output, 2, 1, false));

  GrayRowScaler scaler;
  ASSERT_TRUE(scaler.begin(4, 2, writer));
  const uint8_t first[] = {0, 10, 20, 30};
  const uint8_t second[] = {40, 50, 60, 70};
  ASSERT_TRUE(scaler.writeRow(first, 0));
  EXPECT_EQ(output.bytes.size(), 70);
  ASSERT_TRUE(scaler.writeRow(second, 1));
  ASSERT_EQ(output.bytes.size(), 74);
  EXPECT_EQ(output.bytes[70], 0x10);
}

// Fork: the bounded cover-thumbnail window (5361233e, moved onto the shared writer when upstream #3666
// deleted the converters' own BMP output). A 6x4 image whose centered 2x2 is black on white: only that
// window may reach the file, sized in the header.
TEST(BmpStreamWriter, EmitsOnlyTheCenteredWindow) {
  VectorPrint output;
  BmpStreamWriter writer;
  ASSERT_TRUE(writer.begin(output, 6, 4, true, false, 2, 2));
  EXPECT_EQ(writer.getWidth(), 6);  // the scaler still feeds the whole image
  EXPECT_EQ(writer.getHeight(), 4);
  ASSERT_EQ(output.bytes.size(), 62);
  EXPECT_EQ(read32(output.bytes, 18), 2);
  EXPECT_EQ(read32(output.bytes, 22), static_cast<uint32_t>(-2));
  EXPECT_EQ(read32(output.bytes, 2), 62 + 2 * 4);

  for (int y = 0; y < 4; y++) {
    uint8_t row[6] = {255, 255, 255, 255, 255, 255};
    if (y == 1 || y == 2) row[2] = row[3] = 0;
    ASSERT_TRUE(writer.writeRow(row, y));
  }
  ASSERT_EQ(output.bytes.size(), 62 + 2 * 4);  // rows 0 and 3 consumed, not written
  EXPECT_EQ(output.bytes[62], 0x00);           // columns 2..3 of row 1, both black
  EXPECT_EQ(output.bytes[66], 0x00);           // columns 2..3 of row 2
}

// The row stride follows the window, not the image: a 41-px image pads to 8-byte rows at 1 bpp, its 8-px
// window to 4, so rows sized from the full width would overrun the header's image size. The odd margins
// (33 columns, 3 rows) pin the round-down centring: the window starts at column 16 and row 1.
TEST(BmpStreamWriter, WindowRowStrideAndCenteringFollowTheWindow) {
  VectorPrint output;
  BmpStreamWriter writer;
  ASSERT_TRUE(writer.begin(output, 41, 5, true, false, 8, 2));
  ASSERT_EQ(output.bytes.size(), 62);
  EXPECT_EQ(read32(output.bytes, 18), 8);
  EXPECT_EQ(read32(output.bytes, 22), static_cast<uint32_t>(-2));
  EXPECT_EQ(read32(output.bytes, 34), 2 * 4);  // image size: two 4-byte rows
  EXPECT_EQ(read32(output.bytes, 2), 62 + 2 * 4);

  for (int y = 0; y < 5; y++) {
    uint8_t row[41];
    std::fill(std::begin(row), std::end(row), 255);
    if (y == 0 || y == 4) std::fill(std::begin(row), std::end(row), 0);  // outside the window: never written
    row[16] = 0;              // the window's first column: a window one column further right misses it
    if (y == 1) row[17] = 0;  // tells row 1 (the first emitted) from row 2
    if (y == 3) row[18] = 0;  // and row 3 (one past the window) from both
    ASSERT_TRUE(writer.writeRow(row, y));
  }
  ASSERT_EQ(output.bytes.size(), 62 + 2 * 4);
  EXPECT_EQ(output.bytes[62], 0x3F);  // row 1, columns 16..23: two black, six white
  EXPECT_EQ(output.bytes[63], 0x00);  // row padding
  EXPECT_EQ(output.bytes[64], 0x00);
  EXPECT_EQ(output.bytes[65], 0x00);
  EXPECT_EQ(output.bytes[66], 0x7F);  // row 2: one black
  EXPECT_EQ(output.bytes[67], 0x00);
  EXPECT_EQ(output.bytes[68], 0x00);
  EXPECT_EQ(output.bytes[69], 0x00);
}

TEST(BmpStreamWriter, WindowNoSmallerThanTheImageWritesItWhole) {
  VectorPrint output;
  BmpStreamWriter writer;
  ASSERT_TRUE(writer.begin(output, 2, 1, true, false, 5, 5));
  ASSERT_EQ(output.bytes.size(), 62);
  EXPECT_EQ(read32(output.bytes, 18), 2);
  EXPECT_EQ(read32(output.bytes, 22), UINT32_MAX);
  const uint8_t row[] = {0, 255};
  ASSERT_TRUE(writer.writeRow(row, 0));
  ASSERT_EQ(output.bytes.size(), 66);
  EXPECT_EQ(output.bytes[62], 0x40);
}

TEST(BmpStreamWriter, CalculatesFitAndCropDimensions) {
  int width;
  int height;
  ASSERT_TRUE(calculateBmpOutputSize(600, 900, 480, 800, false, width, height));
  EXPECT_EQ(width, 480);
  EXPECT_EQ(height, 720);
  ASSERT_TRUE(calculateBmpOutputSize(600, 900, 480, 800, true, width, height));
  EXPECT_EQ(width, 533);
  EXPECT_EQ(height, 800);
}

}  // namespace
