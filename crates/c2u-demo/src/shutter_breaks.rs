//! Recover authored Mirage prop breaks from networked entity transitions.

use c2u_scene::{Event, Value, coords};
use csgoproto::EDemoCommands::{
    self, DemFullPacket, DemIsCompressed, DemPacket, DemSignonPacket, DemStop,
};
use csgoproto::message_type::NetMessageType::{
    self, svc_ClearAllStringTables, svc_CreateStringTable, svc_PacketEntities,
    svc_UpdateStringTable,
};
use csgoproto::{CDemoFullPacket, CDemoPacket, CsvcMsgPacketEntities};
use demoparser::first_pass::parser_settings::FirstPassParser;
use demoparser::first_pass::prop_controller::{PropController, PropInfo};
use demoparser::first_pass::read_bits::{Bitreader, DemoParserError, read_varint};
use demoparser::parse_demo::{HEADER_ENDS_AT_BYTE, frame_bytes};
use demoparser::second_pass::collect_data::PropType;
use demoparser::second_pass::entities::Entity;
use demoparser::second_pass::parser_settings::{SecondPassParser, create_huffman_lookup_table};
use demoparser::second_pass::variants::Variant;
use prost::Message;
use snap::raw::{Decoder, decompress_len};
use std::collections::BTreeMap;

// Audited de_mirage entity lump: the intact model's OnBreak enables shutter.l.remainder.
// These are the network resource handles and map origins of the two authored instances.
const WHOLE_MODEL: u64 = 11_762_971_398_363_849_642; // shutter_window_l_breakable.vmdl
const LEFT_MODEL: u64 = 4_280_301_463_763_593_607; // shutter_window_l_remainder.vmdl
const WHOLE_ORIGIN: [f32; 3] = [-1919.0, -269.847_47, -72.0];
const LEFT_ORIGIN: [f32; 3] = [-1888.0, -276.0, -72.0];
// The local entity lump has OnBreak outputs on both covers, and both exact
// model/origin pairs have explicit mid-round deletes in the audited demo.
const COVERS: [Cover; 2] = [
    Cover {
        handle: 1_464_415_991_543_804_818,
        origin: [-1336.0, -974.0, -132.0],
        model: "models/props/de_mirage/wall_hole_cover_sheetmetal.vmdl",
    },
    Cover {
        handle: 17_946_377_788_179_510_994,
        origin: [-1172.0, -432.0, -24.0],
        model: "models/props/de_mirage/wall_hole_b_cover_sheetmetal.vmdl",
    },
];

struct Cover {
    handle: u64,
    origin: [f32; 3],
    model: &'static str,
}

const ORIGIN_TOLERANCE_IN: f32 = 1.0;
const MAX_PACKET_BYTES: usize = 16 * 1024 * 1024;

type ParseResult<T> = Result<T, DemoParserError>;

pub(super) fn recover(bytes: &[u8], map_name: &str, recorded: &[Event]) -> Vec<Event> {
    if !map_name.eq_ignore_ascii_case("de_mirage") {
        return Vec::new();
    }
    // This is supplemental evidence. A demo that the normal player/event passes can
    // read remains usable even if the extra entity scan cannot follow its protocol.
    let reset_ticks: std::collections::BTreeSet<_> = recorded
        .iter()
        .filter(|event| {
            matches!(
                event.name.as_str(),
                "round_prestart" | "round_start" | "round_poststart" | "cs_pre_restart"
            )
        })
        .map(|event| event.tick)
        .collect();
    let mut events = scan(frame_bytes(bytes)).unwrap_or_default();
    events.retain(|event| !reset_ticks.contains(&event.tick));
    events
}

fn scan(bytes: &[u8]) -> ParseResult<Vec<Event>> {
    let huffman = create_huffman_lookup_table();
    let inputs = super::parser_inputs(&Vec::new(), Vec::new(), &huffman)
        .map_err(|_| DemoParserError::MalformedMessage)?;
    let mut first = FirstPassParser::new(&inputs);
    let mut metadata = first.parse_demo(bytes, false)?;
    let mut classes = metadata.cls_by_id.clone();
    let Some(class_index) = classes
        .iter()
        .position(|class| class.name == "CDynamicProp")
    else {
        return Ok(Vec::new());
    };
    // The normal parser assigns no property IDs to CDynamicProp. Register its
    // serializer, then tell the same decoder which of its fields to retain.
    let mut props = metadata.prop_controller.clone();
    props.find_prop_name_paths(&mut classes[class_index].serializer);
    let Some(fields) = ShutterFields::register(class_index as u32, &mut props) else {
        return Ok(Vec::new());
    };
    metadata.cls_by_id = &classes;
    metadata.prop_controller = &props;
    let mut parser = SecondPassParser::new(metadata, HEADER_ENDS_AT_BYTE, true, None)?;
    let mut decoder = Decoder::new();
    let mut decompressed = Vec::new();
    let mut messages = Vec::new();
    let mut events = Vec::new();
    let mut tick_evidence = TickEvidence::default();
    let mut offset = HEADER_ENDS_AT_BYTE;
    while bytes.len().saturating_sub(offset) >= 3 {
        let command = read_varint(bytes, &mut offset)?;
        let tick = read_varint(bytes, &mut offset)? as i32;
        let size = read_varint(bytes, &mut offset)? as usize;
        let compressed = command & DemIsCompressed as u32 != 0;
        let command = EDemoCommands::try_from((command & !(DemIsCompressed as u32)) as i32);
        if command == Ok(DemStop) {
            tick_evidence.finish(&parser.entities, &fields, &mut events);
            return Ok(events);
        }
        let Some(payload) = bytes
            .get(offset..)
            .and_then(|remaining| remaining.get(..size))
        else {
            // A partial final frame may contain further changes to this tick.
            return Ok(events);
        };
        offset += size;
        if !matches!(command, Ok(DemPacket | DemSignonPacket | DemFullPacket)) {
            continue;
        }
        if size > MAX_PACKET_BYTES {
            return Err(DemoParserError::MalformedMessage);
        }
        if tick_evidence.tick != Some(tick) {
            if tick_evidence.tick.is_some_and(|last| tick < last) {
                return Err(DemoParserError::MalformedMessage);
            }
            tick_evidence.finish(&parser.entities, &fields, &mut events);
            tick_evidence = TickEvidence::new(tick, fields.snapshot(&parser.entities));
        }
        let payload = if compressed {
            let len = decompress_len(payload).map_err(|_| DemoParserError::MalformedMessage)?;
            if len > MAX_PACKET_BYTES {
                return Err(DemoParserError::MalformedMessage);
            }
            decompressed.resize(len, 0);
            decoder
                .decompress(payload, &mut decompressed)
                .map_err(|_| DemoParserError::MalformedMessage)?;
            &decompressed
        } else {
            payload
        };
        parser.tick = tick;
        if command == Ok(DemFullPacket) {
            // Seek snapshots aren't a temporal transition. As in demoparser's
            // sequential mode, keep the live entities and refresh string-table baselines.
            let packet =
                CDemoFullPacket::decode(payload).map_err(|_| DemoParserError::MalformedMessage)?;
            parser.parse_full_packet_stringtables(&packet);
            tick_evidence.invalidate();
        } else {
            if command == Ok(DemSignonPacket) {
                tick_evidence.invalidate();
            }
            let packet =
                CDemoPacket::decode(payload).map_err(|_| DemoParserError::MalformedMessage)?;
            read_packet(
                &mut parser,
                packet.data(),
                &mut messages,
                &fields,
                &mut tick_evidence,
            )?;
        }
    }
    if offset == bytes.len() {
        tick_evidence.finish(&parser.entities, &fields, &mut events);
    }
    Ok(events)
}

fn read_packet(
    parser: &mut SecondPassParser<'_>,
    bytes: &[u8],
    buffer: &mut Vec<u8>,
    fields: &ShutterFields,
    evidence: &mut TickEvidence,
) -> ParseResult<()> {
    let mut bits = Bitreader::new(bytes);
    while bits.bits_remaining().unwrap_or_default() > 8 {
        let kind = NetMessageType::from(bits.read_u_bit_var()? as i32);
        let len = bits.read_varint()? as usize;
        if len > bits.bits_remaining().unwrap_or_default() / 8 {
            return Err(DemoParserError::MalformedMessage);
        }
        if !matches!(
            kind,
            svc_PacketEntities
                | svc_CreateStringTable
                | svc_UpdateStringTable
                | svc_ClearAllStringTables
        ) {
            bits.skip((len * 8) as u32);
            continue;
        }
        buffer.resize(len, 0);
        bits.read_n_bytes_mut(len, buffer)?;
        match kind {
            svc_PacketEntities => {
                let packet = CsvcMsgPacketEntities::decode(buffer.as_slice())
                    .map_err(|_| DemoParserError::MalformedMessage)?;
                if !packet.legacy_is_delta()
                    || packet.delta_from.is_none_or(|from| from < 0)
                    || packet.pending_full_frame()
                {
                    if packet.legacy_is_delta == Some(false) {
                        parser.entities.fill(None);
                    }
                    evidence.invalidate();
                }
                if evidence.whole_before.is_some()
                    || evidence.covers_before.iter().any(Option::is_some)
                {
                    let class_bits = (parser.cls_by_id.len() as f32).log2().ceil() as u32;
                    evidence.read_commands(&packet, class_bits, fields.class_id)?;
                }
                parser.parse_packet_ents(buffer, false)?;
            }
            svc_CreateStringTable => parser.parse_create_stringtable(buffer)?,
            svc_UpdateStringTable => parser.update_string_table(buffer)?,
            svc_ClearAllStringTables => {
                parser.string_tables.clear();
                evidence.invalidate();
            }
            _ => unreachable!(),
        }
    }
    Ok(())
}

struct ShutterFields {
    class_id: u32,
    model: u32,
    cell: [u32; 3],
    offset: [u32; 3],
}

impl ShutterFields {
    fn register(class_id: u32, props: &mut PropController) -> Option<Self> {
        let mut register = |suffix: &str| {
            let name = format!("CDynamicProp.CBodyComponentBaseAnimGraph.{suffix}");
            let id = *props.name_to_id.get(&name)?;
            // compute_needed reads the ID. This pass never collects player columns.
            props.prop_infos.push(PropInfo {
                id,
                prop_type: PropType::Player,
                prop_name: name.clone(),
                prop_friendly_name: name,
                is_player_prop: false,
            });
            Some(id)
        };
        Some(Self {
            class_id,
            model: register("m_hModel")?,
            cell: [
                register("m_cellX")?,
                register("m_cellY")?,
                register("m_cellZ")?,
            ],
            offset: [
                register("m_vecX")?,
                register("m_vecY")?,
                register("m_vecZ")?,
            ],
        })
    }

    fn identify(&self, entity: &Entity) -> Option<(bool, PropInstance)> {
        if entity.cls_id != self.class_id {
            return None;
        }
        let (whole, expected) = match entity.props.get(&self.model)? {
            Variant::U64(WHOLE_MODEL) => (true, WHOLE_ORIGIN),
            Variant::U64(LEFT_MODEL) => (false, LEFT_ORIGIN),
            _ => return None,
        };
        let origin = self.origin(entity)?;
        for axis in 0..3 {
            let distance = (origin[axis] - expected[axis]).abs();
            if !distance.is_finite() || distance > ORIGIN_TOLERANCE_IN {
                return None;
            }
        }
        Some((
            whole,
            PropInstance {
                id: entity.entity_id,
                origin,
            },
        ))
    }

    fn origin(&self, entity: &Entity) -> Option<[f32; 3]> {
        let mut origin = [0.0; 3];
        for axis in 0..3 {
            let (Variant::U32(cell), Variant::F32(offset)) = (
                entity.props.get(&self.cell[axis])?,
                entity.props.get(&self.offset[axis])?,
            ) else {
                return None;
            };
            // Source 2 cell coordinates, as in demoparser's player position decoder.
            origin[axis] = (*cell as f32) * 512.0 - 16_384.0 + offset;
        }
        Some(origin)
    }

    fn snapshot(&self, entities: &[Option<Entity>]) -> PropSnapshot {
        let mut result = PropSnapshot::default();
        for entity in entities.iter().flatten() {
            if entity.cls_id != self.class_id {
                continue;
            }
            if let Some(Variant::U64(model)) = entity.props.get(&self.model) {
                if let Some(index) = COVERS.iter().position(|cover| cover.handle == *model) {
                    if let Some(origin) = self.origin(entity).filter(|origin| {
                        origin
                            .iter()
                            .zip(COVERS[index].origin)
                            .all(|(a, b)| (a - b).abs() <= ORIGIN_TOLERANCE_IN)
                    }) {
                        let instance = PropInstance {
                            id: entity.entity_id,
                            origin,
                        };
                        result.cover_ambiguous[index] |=
                            result.covers[index].replace(instance).is_some();
                    }
                }
            }
            if let Some((whole, instance)) = self.identify(entity) {
                let slot = if whole {
                    &mut result.whole
                } else {
                    &mut result.left
                };
                result.ambiguous |= slot.replace(instance).is_some();
            }
        }
        result
    }
}

#[derive(Clone, Copy)]
struct PropInstance {
    id: i32,
    origin: [f32; 3],
}

#[derive(Default)]
struct PropSnapshot {
    whole: Option<PropInstance>,
    left: Option<PropInstance>,
    ambiguous: bool,
    covers: [Option<PropInstance>; COVERS.len()],
    cover_ambiguous: [bool; COVERS.len()],
}

#[derive(Default)]
struct TickEvidence {
    tick: Option<i32>,
    whole_before: Option<PropInstance>,
    removed: bool,
    created: Vec<i32>,
    covers_before: [Option<PropInstance>; COVERS.len()],
    covers_removed: [bool; COVERS.len()],
}

impl TickEvidence {
    fn new(tick: i32, before: PropSnapshot) -> Self {
        Self {
            tick: Some(tick),
            whole_before: before
                .whole
                .filter(|_| tick >= 0 && before.left.is_none() && !before.ambiguous),
            covers_before: std::array::from_fn(|i| {
                before.covers[i].filter(|_| tick >= 0 && !before.cover_ambiguous[i])
            }),
            ..Self::default()
        }
    }

    fn invalidate(&mut self) {
        self.whole_before = None;
        self.covers_before.fill(None);
    }

    fn read_commands(
        &mut self,
        packet: &CsvcMsgPacketEntities,
        class_bits: u32,
        prop_class: u32,
    ) -> ParseResult<()> {
        // Per-entity bit lengths let us inspect the operation headers without
        // duplicating the serializer, baseline, or field update decoding.
        let mut bits = Bitreader::new(packet.entity_data());
        let mut lengths = Bitreader::new(packet.serialized_entities());
        let mut id = -1_i64;
        let num_entries = packet.updated_entries();
        if num_entries < 0 {
            return Err(DemoParserError::MalformedMessage);
        }
        for _ in 0..num_entries {
            if bits.bits_remaining().unwrap_or_default() < 8 {
                return Err(DemoParserError::MalformedMessage);
            }
            id += i64::from(bits.read_u_bit_var()?) + 1;
            let id = i32::try_from(id).map_err(|_| DemoParserError::MalformedMessage)?;
            match bits.read_nbits(2)? {
                0b11 => {
                    // 11 is an explicit delete. 01 can just be a leave-PVS.
                    self.removed |= self.whole_before.is_some_and(|whole| whole.id == id);
                    for (index, cover) in self.covers_before.iter().enumerate() {
                        self.covers_removed[index] |= cover.is_some_and(|cover| cover.id == id);
                    }
                    continue;
                }
                0b01 => continue,
                0b10 => {
                    let class = bits.read_nbits(class_bits)?;
                    bits.skip(17); // entity serial, decoded by the same header layout upstream
                    bits.read_varint()?;
                    if class == prop_class {
                        self.created.push(id);
                    }
                }
                _ => {
                    if packet.has_pvs_vis_bits_deprecated() != 0 && bits.read_nbits(2)? & 1 != 0 {
                        continue;
                    }
                }
            }
            if lengths.bits_remaining().unwrap_or_default() < 8 {
                return Err(DemoParserError::MalformedMessage);
            }
            let len = lengths.read_varint()?;
            if len as usize > bits.bits_remaining().unwrap_or_default() {
                return Err(DemoParserError::MalformedMessage);
            }
            bits.skip(len);
        }
        if bits.bit_pos() > packet.entity_data().len() * 8
            || lengths.bit_pos() != packet.serialized_entities().len() * 8
        {
            return Err(DemoParserError::MalformedMessage);
        }
        Ok(())
    }

    fn finish(&self, entities: &[Option<Entity>], fields: &ShutterFields, events: &mut Vec<Event>) {
        if !self.removed && !self.covers_removed.iter().any(|&removed| removed) {
            return;
        }
        let Some(tick) = self.tick else { return };
        let after = fields.snapshot(entities);
        for (index, cover) in COVERS.iter().enumerate() {
            if self.covers_removed[index]
                && after.covers[index].is_none()
                && let Some(before) = self.covers_before[index]
            {
                events.push(Event {
                    tick,
                    name: "break_prop".into(),
                    fields: BTreeMap::from([
                        (
                            "position".into(),
                            Value::Vec3(coords::vector(before.origin)),
                        ),
                        ("model".into(), Value::Str(cover.model.into())),
                        ("evidence".into(), Value::Str("entity_removed".into())),
                    ]),
                });
            }
        }
        if let Some(event) = self.event(after) {
            events.push(event);
        }
    }

    fn event(&self, after: PropSnapshot) -> Option<Event> {
        let whole = self.whole_before?;
        let left = after.left?;
        if !self.removed
            || !self.created.contains(&left.id)
            || after.whole.is_some()
            || after.ambiguous
        {
            return None;
        }
        Some(Event {
            tick: self.tick?,
            name: "break_prop".into(),
            fields: BTreeMap::from([
                ("position".into(), Value::Vec3(coords::vector(whole.origin))),
                ("evidence".into(), Value::Str("entity_removed".into())),
            ]),
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use demoparser::second_pass::entities::EntityType;

    const WHOLE: PropInstance = PropInstance {
        id: 3,
        origin: WHOLE_ORIGIN,
    };
    const LEFT: PropInstance = PropInstance {
        id: 5,
        origin: LEFT_ORIGIN,
    };

    fn intact(tick: i32) -> TickEvidence {
        TickEvidence::new(
            tick,
            PropSnapshot {
                whole: Some(WHOLE),
                ..PropSnapshot::default()
            },
        )
    }

    fn left_only() -> PropSnapshot {
        PropSnapshot {
            left: Some(LEFT),
            ..PropSnapshot::default()
        }
    }

    fn observe_delete(evidence: &mut TickEvidence, operation: u8) {
        // The first six bits encode the initial entity-index delta, then the two-bit operation.
        let packet = CsvcMsgPacketEntities {
            updated_entries: Some(1),
            entity_data: Some(vec![WHOLE.id as u8 | operation << 6].into()),
            ..CsvcMsgPacketEntities::default()
        };
        evidence.read_commands(&packet, 8, 2).unwrap();
    }

    #[test]
    fn only_explicit_removal_and_new_left_in_the_same_tick_are_evidence() {
        let mut change = intact(400);
        change.created.push(LEFT.id);
        observe_delete(&mut change, 0b01);
        assert!(change.event(left_only()).is_none(), "leave PVS");
        observe_delete(&mut change, 0b11);
        assert!(
            change.event(PropSnapshot::default()).is_none(),
            "removed without left"
        );
        assert!(
            change
                .event(PropSnapshot {
                    whole: Some(WHOLE),
                    ..left_only()
                })
                .is_none(),
            "whole still present"
        );
        assert!(
            change
                .event(PropSnapshot {
                    ambiguous: true,
                    ..left_only()
                })
                .is_none(),
            "ambiguous matches"
        );
        let event = change.event(left_only()).unwrap();
        assert_eq!(event.tick, 400);
        assert_eq!(
            event.fields.get("position"),
            Some(&Value::Vec3(coords::vector(WHOLE_ORIGIN)))
        );

        let mut later = TickEvidence::new(401, PropSnapshot::default());
        later.created.push(LEFT.id);
        assert!(
            later.event(left_only()).is_none(),
            "left appears a tick after the removal"
        );
        change.invalidate();
        assert!(
            change.event(left_only()).is_none(),
            "no evidence at a snapshot boundary"
        );

        let mut already_broken = TickEvidence::new(
            500,
            PropSnapshot {
                whole: Some(WHOLE),
                ..left_only()
            },
        );
        already_broken.created.push(LEFT.id);
        observe_delete(&mut already_broken, 0b11);
        assert!(
            already_broken.event(left_only()).is_none(),
            "left already existed"
        );
    }

    #[test]
    fn requires_the_audited_class_model_and_complete_origin() {
        let fields = ShutterFields {
            class_id: 2,
            model: 0,
            cell: [1, 2, 3],
            offset: [4, 5, 6],
        };
        let mut entity = Entity {
            cls_id: fields.class_id,
            entity_id: WHOLE.id,
            entity_type: EntityType::Normal,
            props: [
                (0, Variant::U64(WHOLE_MODEL)),
                (1, Variant::U32(28)),
                (2, Variant::U32(30)),
                (3, Variant::U32(30)),
                (4, Variant::F32(129.0)),
                (5, Variant::F32(754.125)),
                (6, Variant::F32(952.0)),
            ]
            .into_iter()
            .collect(),
        };
        let (whole, instance) = fields.identify(&entity).unwrap();
        assert!(whole);
        assert_eq!(instance.origin, [-1919.0, -269.875, -72.0]);
        entity.cls_id += 1;
        assert!(fields.identify(&entity).is_none());
        entity.cls_id = fields.class_id;
        entity.props.insert(fields.model, Variant::U64(LEFT_MODEL));
        assert!(
            fields.identify(&entity).is_none(),
            "right model at wrong location"
        );
        entity.props.insert(fields.model, Variant::U64(WHOLE_MODEL));
        entity.props.remove(&fields.offset[0]);
        assert!(fields.identify(&entity).is_none(), "missing coordinate");
        entity
            .props
            .insert(fields.offset[0], Variant::F32(f32::NAN));
        assert!(fields.identify(&entity).is_none(), "malformed coordinate");
    }
}
