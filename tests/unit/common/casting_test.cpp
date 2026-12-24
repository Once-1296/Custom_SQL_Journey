#include "common/casting.h"

#include "support/expect_assert.h"

#include <gtest/gtest.h>

#include <type_traits>

namespace mapsql
{
namespace
{

// A miniature tagged hierarchy, built the way MapSQL's syntax and plan nodes will be:
//
//     Shape
//     ├── Circle
//     └── Rectangle
//         └── Square
class Shape
{
public:
    enum class Kind
    {
        kCircle,
        kRectangle,
        kSquare,
    };

    Kind GetKind() const { return kind_; }

protected:
    explicit Shape(Kind kind) : kind_(kind) {}

private:
    Kind kind_;
};

class Circle : public Shape
{
public:
    Circle() : Shape(Kind::kCircle) {}
    static bool classof(const Shape *shape) { return shape->GetKind() == Kind::kCircle; }
};

class Rectangle : public Shape
{
public:
    Rectangle() : Shape(Kind::kRectangle) {}
    // A Square is a Rectangle too, so Rectangle accepts both kinds.
    static bool classof(const Shape *shape)
    {
        return shape->GetKind() == Kind::kRectangle || shape->GetKind() == Kind::kSquare;
    }

protected:
    explicit Rectangle(Kind kind) : Shape(kind) {}
};

class Square : public Rectangle
{
public:
    Square() : Rectangle(Kind::kSquare) {}
    static bool classof(const Shape *shape) { return shape->GetKind() == Kind::kSquare; }
};

TEST(CastingTest, IsaChecksTheKindTag)
{
    const Circle circle;
    const Shape &shape = circle;
    EXPECT_TRUE(isa<Circle>(shape));
    EXPECT_FALSE(isa<Rectangle>(shape));
    EXPECT_FALSE(isa<Square>(shape));
}

TEST(CastingTest, IsaRecognisesSubclasses)
{
    const Square square;
    const Rectangle rectangle;
    const Shape &square_shape = square;
    const Shape &rectangle_shape = rectangle;
    EXPECT_TRUE(isa<Rectangle>(square_shape)); // a Square is a Rectangle
    EXPECT_TRUE(isa<Square>(square_shape));
    EXPECT_FALSE(isa<Square>(rectangle_shape)); // but not every Rectangle is a Square
}

TEST(CastingTest, IsaAcceptsSeveralCandidateTypes)
{
    const Circle circle;
    const Rectangle rectangle;
    const Shape &circle_shape = circle;
    const Shape &rectangle_shape = rectangle;
    EXPECT_TRUE((isa<Circle, Square>(circle_shape)));
    EXPECT_FALSE((isa<Circle, Square>(rectangle_shape)));
}

TEST(CastingTest, IsaWorksOnPointersAndReferences)
{
    const Square square;
    const Shape *pointer = &square;
    const Shape &reference = square;
    EXPECT_TRUE(isa<Square>(pointer));
    EXPECT_TRUE(isa<Square>(reference));
}

TEST(CastingTest, AnUpcastAlwaysSucceeds)
{
    // Shape has no classof(): isa<> knows every Circle is a Shape without asking.
    Circle circle;
    EXPECT_TRUE(isa<Shape>(circle));
    EXPECT_EQ(cast<Shape>(&circle), &circle);
}

TEST(CastingTest, CastReturnsTheSameObjectAsTheDerivedType)
{
    Square square;
    Shape *shape = &square;
    Square *as_square = cast<Square>(shape);
    Rectangle &as_rectangle = cast<Rectangle>(*shape);
    EXPECT_EQ(as_square, &square);
    EXPECT_EQ(&as_rectangle, &square);
}

TEST(CastingTest, CastsKeepConstness)
{
    const Square square;
    const Shape *shape = &square;
    static_assert(std::is_same_v<decltype(cast<Square>(shape)), const Square *>);
    static_assert(std::is_same_v<decltype(cast<Square>(*shape)), const Square &>);
    static_assert(std::is_same_v<decltype(dyn_cast<Square>(shape)), const Square *>);
    EXPECT_EQ(cast<Square>(shape), &square);
}

TEST(CastingTest, DynCastReturnsNullWhenTheTypeDoesNotMatch)
{
    Circle circle;
    Shape *shape = &circle;
    EXPECT_EQ(dyn_cast<Circle>(shape), &circle);
    EXPECT_EQ(dyn_cast<Rectangle>(shape), nullptr);
}

TEST(CastingTest, IfPresentVariantsAcceptNull)
{
    Square square;
    Shape *something = &square;
    Shape *nothing = nullptr;
    EXPECT_TRUE(isa_and_present<Square>(something));
    EXPECT_FALSE(isa_and_present<Square>(nothing));
    EXPECT_EQ(dyn_cast_if_present<Square>(something), &square);
    EXPECT_EQ(dyn_cast_if_present<Square>(nothing), nullptr);
}

TEST(CastingDeathTest, CastToTheWrongTypeAsserts)
{
    Circle circle;
    Shape *shape = &circle;
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(cast<Square>(shape)));
}

TEST(CastingDeathTest, IsaOnANullPointerAsserts)
{
    const Shape *nothing = nullptr;
    MAPSQL_EXPECT_ASSERT_FAILURE(static_cast<void>(isa<Circle>(nothing)));
}

} // namespace
} // namespace mapsql
