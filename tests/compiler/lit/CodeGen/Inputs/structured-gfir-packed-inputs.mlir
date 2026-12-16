// A Struct reaches child preparations whole: from a FIFO view, from a
// child's whole output, through a StructCreate around either of them, and
// as one literal when a StructCreate holds only constants.
#loc = {path = "packed.py", line = 1 : i64, column = 1 : i64, end_line = 1 : i64, end_column = 2 : i64}
#origin = {site = {definition = @Packed, ast_path = []}, expansion = []}
#w1 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<1>}}>
#w8 = #ac.static_expr<{kind = "literal", location = #loc, origin = #origin, value = {kind = "integer", value = #ac.math_int<8>}}>
!bit = !ac.bits<#w1>
!byte = !ac.bits<#w8>
!Item = !ac.struct<"Item">
!Frame = !ac.struct<"Frame">

module attributes {gfir.contract = 1 : i64} {
  ac.struct "Item" fields [{name = "data", type = !byte}, {name = "tag", type = !byte}]
  ac.struct "Frame" fields [{name = "valid", type = !bit}, {name = "item", type = !Item}]
  gfir.primitive @Fifo native "fifo" version 1
      {element = !Item, depth = 2 : i64, latency = 1 : i64, ready_policy = "local_occupancy"}

  gfir.module @Source(%data: !byte, %tag: !byte) -> (!Item)
      attributes {source_owner = {package = "", path = "packed.py"}, input_names = ["data", "tag"],
                  output_names = ["held"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !byte
    %empty = ac.struct.create(%zero, %zero) : (!byte, !byte) -> !Item
    gfir.var @held init %empty : !Item
    gfir.rule @hold(%data = %data : !byte, %tag = %tag : !byte) -> () {
      %item = ac.struct.create(%data, %tag) : (!byte, !byte) -> !Item
      gfir.write @held, %item : !Item
      gfir.yield
    }
    %out = gfir.read @held : !Item
    gfir.yield %out : !Item
  }

  // The item arrives whole: two fields share one packed parameter.
  gfir.module @Tap(%item: !Item) -> (!byte)
      attributes {source_owner = {package = "", path = "packed.py"}, input_names = ["item"],
                  output_names = ["mixed"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !byte
    gfir.var @mixed init %zero : !byte
    %data = ac.struct.get %item["data"] : (!Item) -> !byte
    %tag = ac.struct.get %item["tag"] : (!Item) -> !byte
    gfir.rule @mix(%data = %data : !byte, %tag = %tag : !byte) -> () {
      %value = "ac.bits.binary"(%data, %tag) {opcode = "xor"} : (!byte, !byte) -> !byte
      gfir.write @mixed, %value : !byte
      gfir.yield
    }
    %out = gfir.read @mixed : !byte
    gfir.yield %out : !byte
  }

  // A nested field path and a scalar guard share one packed parameter.
  gfir.module @Gate(%frame: !Frame) -> (!byte)
      attributes {source_owner = {package = "", path = "packed.py"}, input_names = ["frame"],
                  output_names = ["latched"], domains = ["default"]} {
    %zero = "ac.bits.constant4"() {pattern = "00000000"} : () -> !byte
    gfir.var @latched init %zero : !byte
    %valid = ac.struct.get %frame["valid"] : (!Frame) -> !bit
    %item = ac.struct.get %frame["item"] : (!Frame) -> !Item
    %data = ac.struct.get %item["data"] : (!Item) -> !byte
    %tag = ac.struct.get %item["tag"] : (!Item) -> !byte
    gfir.rule @latch(%enabled = %valid : !bit, %data = %data : !byte, %tag = %tag : !byte) -> () {
      gfir.guard %enabled : !bit
      %value = "ac.bits.binary"(%data, %tag) {opcode = "xor"} : (!byte, !byte) -> !byte
      gfir.write @latched, %value : !byte
      gfir.yield
    }
    %out = gfir.read @latched : !byte
    gfir.yield %out : !byte
  }

  // A gated Rule result is a whole output that is only sometimes available.
  gfir.module @Offer(%send: !bit, %data: !byte, %tag: !byte) -> (!Item)
      attributes {source_owner = {package = "", path = "packed.py"}, input_names = ["send", "data", "tag"],
                  output_names = ["item"], domains = ["default"]} {
    gfir.rule @offer(%enabled = %send : !bit, %data = %data : !byte, %tag = %tag : !byte) -> (!Item) {
      gfir.guard %enabled : !bit
      %item = ac.struct.create(%data, %tag) : (!byte, !byte) -> !Item
      gfir.yield %item : !Item
    }
    %out = gfir.result @offer[0] : !Item
    gfir.yield %out : !Item
  }

  gfir.module @Packed(%offer: !bit, %data: !byte, %tag: !byte, %take: !bit, %note: !Item) -> (!byte, !byte, !byte, !byte, !byte, !byte, !byte, !byte)
      attributes {source_owner = {package = "", path = "packed.py"}, input_names = ["offer", "data", "tag", "take", "note"],
                  output_names = ["queued", "sourced", "gated", "gated_source", "offered", "tied", "hazy", "mixed"], domains = ["default"]} {
    gfir.instance @queue of @Fifo
    %item = ac.struct.create(%data, %tag) : (!byte, !byte) -> !Item
    %ready = gfir.call @queue["raw_in"](%offer, %item) : (!bit, !Item) -> !bit
    %valid, %head = gfir.call @queue["raw_out"](%take) : (!bit) -> (!bit, !Item)
    gfir.instance @source of @Source
    %held = gfir.call @source(%data, %tag) : (!byte, !byte) -> (!Item)
    gfir.instance @tap_queue of @Tap
    %queued = gfir.call @tap_queue(%head) : (!Item) -> (!byte)
    gfir.instance @tap_source of @Tap
    %sourced = gfir.call @tap_source(%held) : (!Item) -> (!byte)
    gfir.instance @gate_queue of @Gate
    %frame = ac.struct.create(%valid, %head) : (!bit, !Item) -> !Frame
    %gated = gfir.call @gate_queue(%frame) : (!Frame) -> (!byte)
    gfir.instance @gate_source of @Gate
    %framed = ac.struct.create(%offer, %held) : (!bit, !Item) -> !Frame
    %gated_source = gfir.call @gate_source(%framed) : (!Frame) -> (!byte)
    gfir.instance @offer of @Offer
    %sent = gfir.call @offer(%offer, %data, %tag) : (!bit, !byte, !byte) -> (!Item)
    gfir.instance @tap_offer of @Tap
    %offered = gfir.call @tap_offer(%sent) : (!Item) -> (!byte)
    %tied_data = "ac.bits.constant4"() {pattern = "00110011"} : () -> !byte
    %tied_tag = "ac.bits.constant4"() {pattern = "00100010"} : () -> !byte
    %tied_item = ac.struct.create(%tied_data, %tied_tag) : (!byte, !byte) -> !Item
    gfir.instance @tap_tied of @Tap
    %tied = gfir.call @tap_tied(%tied_item) : (!Item) -> (!byte)
    %hazy_data = "ac.bits.constant4"() {pattern = "xxxxxxxx"} : () -> !byte
    %hazy_item = ac.struct.create(%hazy_data, %tied_tag) : (!byte, !byte) -> !Item
    gfir.instance @tap_hazy of @Tap
    %hazy = gfir.call @tap_hazy(%hazy_item) : (!Item) -> (!byte)
    // A pure output slices an input port field by field in Work().
    %note_data = ac.struct.get %note["data"] : (!Item) -> !byte
    %note_tag = ac.struct.get %note["tag"] : (!Item) -> !byte
    %mixed = "ac.bits.binary"(%note_data, %note_tag) {opcode = "xor"} : (!byte, !byte) -> !byte
    gfir.yield %queued, %sourced, %gated, %gated_source, %offered, %tied, %hazy, %mixed : !byte, !byte, !byte, !byte, !byte, !byte, !byte, !byte
  }
  gfir.root @Packed kind "module" {
    domains = [{name = "default", edge = "rising", clock = {generated = "pyc_clk"}, reset = {generated = "pyc_rst"}}]
  }
}
