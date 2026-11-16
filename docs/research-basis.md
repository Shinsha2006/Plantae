# Research basis for turning impedance into plain words

Compiled 16 Nov 2026 from web searches. I read search summaries and abstracts,
not the full papers. Before any of this goes on a DOST slide, open each source
and confirm the number quoted from it.

## What the literature supports

| Claim Plantae relies on | Support | Source |
|---|---|---|
| Tissue impedance rises as a plant loses water and falls after watering | Stem impedance in tobacco and apple rose while drying and dropped after watering | Garlando, Bar-On et al., "Towards Optimal Green Plant Irrigation: Watering and Body Electrical Impedance", IEEE ISCAS 2020 |
| The change is fast enough to act on | Impedance rose about 25 % in under an hour of chemically induced drought, and within a few hours of withholding water | Reynolds et al., "Rapid Drought Stress Detection in Plants Using Bioimpedance Measurements and Analysis", IEEE Trans. AgriFood Electronics 1(2), 2023 |
| Low frequency is the right place to look for water status | The same group focused on 5 Hz because it follows the extracellular fluid drying; extracellular resistance changed before intracellular | Reynolds et al. 2023 |
| Impedance tracks leaf water content across crops | Strong correlation between leaf impedance and relative water content in canola, wheat, soybean and corn | Remote Sensing 12, 1753 (2020) |
| The change can precede visible symptoms | Extracellular resistance moved before visible water-stress symptoms in komatsuna | J. Electrical Bioimpedance, 2026 (joeb-2026-0003) |
| Impedance follows a daily cycle with the environment | Stem impedance varied with the daily cycle of external conditions | Garlando et al., IEEE ISCAS 2021 |
| Tissue acts as resistors plus membrane capacitance | Standard equivalent-circuit description (apoplast and symplast resistance, membrane capacitance) | Van Haeverbeke et al., "Plant impedance spectroscopy: a review of modeling approaches and applications", Frontiers in Plant Science, 2023; Jócsák et al., Theor. Exp. Plant Physiol. 31, 2019 |
| Readings must be corrected for temperature | Biological samples changed by about -1.4 % per degree C on average (range -0.6 to -2.3) | Aktar et al., "Effects of temperature on electrical impedance of biological tissues", J. Electrical Bioimpedance, 2024 |
| Adding impedance improves automatic plant-status classification | A neural network classified plant status more accurately with stem impedance than with environment data alone | Garlando group, 2022 |

## What it does not support, and what the device does about it

1. **Impedance alone cannot tell thirsty from overwatered.** Both leave the tissue
   short of usable water, so both raise impedance. I found no study that separates
   them from impedance by itself; the flooding literature only says root damage
   should be detectable. The device therefore asks for the soil state: from a soil
   probe if one is fitted, otherwise from the grower pressing "Soil feels dry" or
   "Soil feels wet". Without that it says "Water stress" and asks, and does not guess.

2. **There is no universal ohm value for "healthy".** Published values depend on the
   species, the electrode, the spacing and the frequency. The device compares each
   plant with its own level at a moment the grower marked as healthy.

3. **The thresholds are provisional.** +25 % is Reynolds's figure for induced drought
   in their crops and electrodes. +10 % is an early band chosen here. Neither has
   been measured on the crops Plantae targets.

4. **The temperature coefficient is assumed.** The firmware uses 2 % per degree C. The
   one broad study found about 1.4 % on mashed ex-vivo samples. Neither is a
   measurement on an intact snake plant leaf.

5. **Snake plant is an unusual test crop.** It is a CAM succulent: stomata open at
   night, the leaf stores a lot of water, and it tolerates long dry spells. It will
   respond to drought far more slowly than tomato or lettuce, and its daily rhythm
   may be inverted compared with the C3 crops in the papers above. A good first
   demonstration plant, a poor stand-in for greenhouse vegetables.

## The trial that would turn this into evidence

A dry-down and re-water trial on the device itself:

1. Two plants of the same species and size, same pot and medium. Fix the clip spacing.
2. Water both, wait an hour, press "This plant is healthy now" on each.
3. Keep watering one (control). Stop watering the other.
4. Log continuously. Each day weigh both pots (water lost), note the soil by touch,
   and photograph the leaves.
5. When the dry plant shows visible stress, water it and log the recovery.

What to report: the percentage rise at the first day of visible stress, how many
days earlier the device crossed +10 % and +25 %, whether the control stayed inside
the healthy band, and whether the reading came back after watering. Repeat with a
deliberately overwatered plant to test the wet-soil branch.

A fast-responding crop (pechay, lettuce or tomato seedlings) will give a clear
result in days; the snake plant may need weeks.

## Sources

- https://ieee-dataport.org/node/11690
- https://spectrum.ieee.org/plant-monitor
- https://cris.iucc.ac.il/en/publications/towards-optimal-green-plant-irrigation-watering-and-body-electric/
- https://cris.iucc.ac.il/en/publications/analysis-of-in-vivo-plant-stem-impedance-variations-in-relation-w/
- https://mdpi-res.com/d_attachment/remotesensing/remotesensing-12-01753/article_deploy/remotesensing-12-01753.pdf
- https://reference-global.com/download/article/10.2478/joeb-2026-0003.pdf
- https://www.ncbi.nlm.nih.gov/pmc/articles/PMC10426379/
- https://www.ncbi.nlm.nih.gov/pmc/articles/PMC11406437/
- https://iris.polito.it/retrieve/handle/11583/2980510/659888
- https://www.ortobotaniconapoli.it/images/Delpinoa/Delpinoa_n_s_23-24_1981-82_[1984]/Delpinoa_23-24_1981-82_[1984]_307-323.pdf
