#pragma once
#include <memory>
#include <ostream>
#include <utility>
#include <vector>

#include "geo.h"
#include "utl/Logger.h"

namespace grt {

class GRPoint : public PointT
{
 public:
  GRPoint(int l, int x, int y) : PointT(x, y), layer_idx_(l) {}

  int getLayerIdx() const { return layer_idx_; }

  friend std::ostream& operator<<(std::ostream& os, const GRPoint& pt)
  {
    os << "(" << pt.layer_idx_ << ", " << pt.x() << ", " << pt.y() << ")";
    return os;
  }

 private:
  int layer_idx_;
};

class GRTreeNode : public GRPoint
{
 public:
  GRTreeNode(int l, int x, int y) : GRPoint(l, x, y) {}
  GRTreeNode(const GRPoint& point) : GRPoint(point) {}

  const std::vector<std::shared_ptr<GRTreeNode>>& getChildren() const
  {
    return children_;
  }

  void addChild(std::shared_ptr<GRTreeNode> child)
  {
    children_.push_back(std::move(child));
  }

  void removeChild(const std::shared_ptr<GRTreeNode>& child)
  {
    for (auto it = children_.begin(); it != children_.end(); ++it) {
      if (*it == child) {
        children_.erase(it);
        break;
      }
    }
  }

  template <typename Func>
  static void preorder(const std::shared_ptr<GRTreeNode>& node, Func&& visit)
  {
    if (!node) {
      return;
    }
    visit(node);
    for (const auto& child : node->children_) {
      preorder(child, visit);
    }
  }
  static void print(const std::shared_ptr<GRTreeNode>& node,
                    utl::Logger* logger);

 private:
  std::vector<std::shared_ptr<GRTreeNode>> children_;
};

}  // namespace grt
