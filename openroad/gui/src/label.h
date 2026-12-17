// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2025-2025, The OpenROAD Authors

#pragma once

#include <any>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "gui/gui.h"
#include "odb/db.h"
#include "odb/geom.h"
#include "web/core.h"

namespace odb {
class Point;
}  // namespace odb

namespace utl {
class Logger;
}  // namespace utl

namespace gui {

class Label
{
 public:
  Label(const odb::Point& pt,
        const std::string& text,
        const web::Painter::Anchor& anchor,
        const web::Painter::Color& color,
        std::optional<int> size = {},
        std::optional<std::string> name = {});

  odb::Point& getPt() { return pt_; }
  odb::Point getPt() const { return pt_; }
  const std::string& getName() const { return name_; }
  void setName(const std::string& name) { name_ = name; }
  const std::string& getText() const { return text_; }
  void setText(const std::string& text) { text_ = text; }
  web::Painter::Anchor getAnchor() const { return anchor_; }
  void setAnchor(const web::Painter::Anchor& anchor) { anchor_ = anchor; }
  const std::optional<int>& getSize() const { return size_; }
  void setSize(const std::optional<int>& size) { size_ = size; }
  const web::Painter::Color& getColor() const { return color_; }
  void setColor(const web::Painter::Color& color) { color_ = color; }

  const odb::Rect& getOutline() const { return outline_; }
  void setOutline(const odb::Rect& outline) { outline_ = outline; }

 private:
  odb::Point pt_;
  std::string text_;
  web::Painter::Color color_;
  std::optional<int> size_;
  web::Painter::Anchor anchor_;

  std::string name_;

  odb::Rect outline_;
};

using Labels = std::vector<std::unique_ptr<Label>>;

class LabelDescriptor : public web::Descriptor
{
 public:
  LabelDescriptor(const Labels& labels, utl::Logger* logger);

  std::string getName(const std::any& object) const override;
  std::string getTypeName() const override;
  bool getBBox(const std::any& object, odb::Rect& bbox) const override;

  void highlight(const std::any& object, web::Painter& painter) const override;

  Properties getProperties(const std::any& object) const override;
  Editors getEditors(const std::any& object) const override;
  Actions getActions(const std::any& object) const override;
  web::Selected makeSelected(const std::any& object) const override;
  bool lessThan(const std::any& l, const std::any& r) const override;

  void visitAllObjects(
      const std::function<void(const web::Selected&)>& func) const override;

 private:
  static bool editPoint(const std::any& value, odb::Point& pt, bool is_x);

  const Labels& labels_;
  utl::Logger* logger_;
};

}  // namespace gui
