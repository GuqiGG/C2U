//! Resolves agent definition IDs from the local CS2 items_game KeyValues file.

use crate::{AgentExporter, AgentModel, AssetError, Cs2Install};
use std::collections::BTreeMap;
use std::io;
use std::path::Path;

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum Token<'a> {
    Open,
    Close,
    Text(&'a str),
}

pub(crate) struct KeyValues<'a>(pub(crate) &'a str);

impl<'a> KeyValues<'a> {
    pub(crate) fn token(&mut self) -> io::Result<Option<Token<'a>>> {
        loop {
            self.0 = self.0.trim_start();
            if self.0.starts_with("//") {
                self.0 = self.0.find('\n').map_or("", |end| &self.0[end + 1..]);
            } else if self.0.starts_with('[') {
                let end = self.0.find(']').ok_or_else(invalid_items)?;
                self.0 = &self.0[end + 1..];
            } else {
                break;
            }
        }
        let Some(first) = self.0.as_bytes().first().copied() else {
            return Ok(None);
        };
        let token = match first {
            b'{' | b'}' => {
                self.0 = &self.0[1..];
                if first == b'{' {
                    Token::Open
                } else {
                    Token::Close
                }
            }
            b'"' => {
                let rest = &self.0[1..];
                let mut escaped = false;
                let end = rest
                    .bytes()
                    .position(|byte| {
                        let ends_string = byte == b'"' && !escaped;
                        escaped = byte == b'\\' && !escaped;
                        ends_string
                    })
                    .ok_or_else(invalid_items)?;
                self.0 = &rest[end + 1..];
                Token::Text(&rest[..end])
            }
            _ => {
                let end = self
                    .0
                    .find(|ch: char| ch.is_whitespace() || matches!(ch, '{' | '}' | '"'))
                    .unwrap_or(self.0.len());
                let text = &self.0[..end];
                self.0 = &self.0[end..];
                Token::Text(text)
            }
        };
        Ok(Some(token))
    }

    pub(crate) fn entry(&mut self) -> io::Result<Option<(&'a str, Token<'a>)>> {
        match self.token()? {
            Some(Token::Text(key)) => Ok(Some((key, self.token()?.ok_or_else(invalid_items)?))),
            Some(Token::Close) => Ok(None),
            _ => Err(invalid_items()),
        }
    }

    pub(crate) fn skip(&mut self, value: Token<'_>) -> io::Result<()> {
        match value {
            Token::Text(_) => return Ok(()),
            Token::Close => return Err(invalid_items()),
            Token::Open => {}
        }
        let mut depth = 1;
        while depth > 0 {
            match self.token()?.ok_or_else(invalid_items)? {
                Token::Open => depth += 1,
                Token::Close => depth -= 1,
                Token::Text(_) => {}
            }
        }
        Ok(())
    }
}

pub(crate) fn invalid_items() -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, "invalid CS2 items_game.txt")
}

pub(crate) fn read_items_game(
    cs2: &Cs2Install,
    exporter: &Path,
    cache_root: &Path,
) -> Result<String, AssetError> {
    AgentExporter::new(cs2, exporter, cache_root)?.items_text()
}

pub(crate) fn parse_agent_items(text: &str) -> io::Result<BTreeMap<u32, AgentModel>> {
    let mut kv = KeyValues(text.trim_start_matches('﻿'));
    if kv.entry()? != Some(("items_game", Token::Open)) {
        return Err(invalid_items());
    }
    let mut agents = BTreeMap::new();
    while let Some((section, value)) = kv.entry()? {
        if section != "items" || value != Token::Open {
            kv.skip(value)?;
            continue;
        }
        // CS2 uses several sibling "items" blocks rather than one unique key.
        while let Some((id, value)) = kv.entry()? {
            match (id.parse::<u32>(), value) {
                (Ok(id), Token::Open) => {
                    if let Some(model) = read_item(&mut kv)? {
                        agents.insert(id, model);
                    }
                }
                _ => kv.skip(value)?,
            }
        }
    }
    Ok(agents)
}

fn read_item(kv: &mut KeyValues<'_>) -> io::Result<Option<AgentModel>> {
    let mut prefab = "";
    let mut model = "";
    while let Some((key, value)) = kv.entry()? {
        match (key, value) {
            ("prefab", Token::Text(text)) => prefab = text,
            ("model_player", Token::Text(text)) => model = text,
            _ => kv.skip(value)?,
        }
    }
    if prefab
        .split_ascii_whitespace()
        .any(|p| matches!(p, "customplayer" | "customplayertradable"))
    {
        Ok(AgentModel::parse(model).ok())
    } else {
        Ok(None)
    }
}

pub(crate) fn parse_map_models(
    text: &str,
    map: &str,
) -> io::Result<BTreeMap<u32, Vec<AgentModel>>> {
    let mut kv = KeyValues(text.trim_start_matches('\u{feff}'));
    if kv.entry()? != Some(("GameModes.txt", Token::Open)) {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "invalid CS2 gamemodes.txt",
        ));
    }
    let mut defaults = BTreeMap::new();
    while let Some((key, value)) = kv.entry()? {
        if key != "maps" || value != Token::Open {
            kv.skip(value)?;
            continue;
        }
        while let Some((key, value)) = kv.entry()? {
            if !key.eq_ignore_ascii_case(map) || value != Token::Open {
                kv.skip(value)?;
                continue;
            }
            while let Some((key, value)) = kv.entry()? {
                let id = match (key, value) {
                    ("t_models", Token::Open) => 5036,
                    ("ct_models", Token::Open) => 5037,
                    _ => {
                        kv.skip(value)?;
                        continue;
                    }
                };
                let models = defaults.entry(id).or_insert_with(Vec::new);
                while let Some((stem, value)) = kv.entry()? {
                    // GameModes lists bare model names. The family name precedes the variant suffix.
                    let stem = stem.to_ascii_lowercase();
                    let family = stem
                        .split_once("_variant")
                        .map_or(stem.as_str(), |(family, _)| family);
                    if let Ok(model) =
                        AgentModel::parse(&format!("agents/models/{family}/{stem}.vmdl"))
                    {
                        models.push(model);
                    }
                    kv.skip(value)?;
                }
            }
        }
    }
    Ok(defaults)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn preserves_default_models_in_map_order() {
        let text = r#"
            "GameModes.txt" {
                "mapgroups" { "de_mirage" { "t_models" { "tm_phoenix" "" } } }
                "maps" {
                    "de_mirage" {
                        "t_models" { "tm_leet_variantA" "" "tm_leet_variantB" "" }
                        "ct_models" { "ctm_sas" "" }
                    }
                    "de_nuke" { "ct_models" { "ctm_gign" "" } }
                }
            }
        "#;
        let models = parse_map_models(text, "de_mirage").unwrap();
        assert_eq!(
            models[&5036][0].resource_path(),
            "agents/models/tm_leet/tm_leet_varianta.vmdl_c"
        );
        assert_eq!(
            models[&5036][1].resource_path(),
            "agents/models/tm_leet/tm_leet_variantb.vmdl_c"
        );
        assert_eq!(
            models[&5037][0].resource_path(),
            "agents/models/ctm_sas/ctm_sas.vmdl_c"
        );
    }

    #[test]
    fn uses_agent_definitions_across_sibling_sections() {
        let text = r#"
            "items_game" {
                // A map-dependent default keeps the local definition's model.
                "items" {
                    "5037" { "prefab" "customplayer" "model_player" "agents/models/ctm_sas/ctm_sas.vmdl" "baseitem" "1" }
                    "5500" { "prefab" "customplayertradable" "model_player" "agents/models/tm_balkan/tm_balkan_variantf.vmdl" }
                }
                "nested" { "items" { "5501" { "prefab" "customplayer" "model_player" "agents/models/tm_balkan/tm_balkan_variantf.vmdl" } } }
                "items" {
                    "5601" { "prefab" "customplayertradable" "model_player" "agents/models/ctm_sas/ctm_sas_variantf.vmdl" }
                    "9999" { "prefab" "customplayer" "model_player" "agents/models/ctm_sas/../ctm_sas.vmdl" }
                }
            }
        "#;
        let items = parse_agent_items(text).unwrap();
        assert_eq!(
            items.keys().copied().collect::<Vec<_>>(),
            [5037, 5500, 5601]
        );
        assert_eq!(
            items[&5601].resource_path(),
            "agents/models/ctm_sas/ctm_sas_variantf.vmdl_c"
        );
    }
}
