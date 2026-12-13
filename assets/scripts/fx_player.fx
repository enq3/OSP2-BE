// Player effects. Ported from the base_player.fx of q3mme.
//
// Unlike q3mme: the teleport scripts play no sound, the cgame plays it. The
// sprites over the head (talking, medals, connection) are no scripts here:
// they stay the cgame's own.
//
// The pieces of a body and its blood are scripts too, and look as the ones
// the cgame makes itself, which it still does with cg_fx 0. The cgame says
// what happened and the scripts say how it looks: for a body torn apart
// where it was, how fast it flew and what tore it; for a hit where the wound
// is and what made it. The rules stay with the cgame: whose blood is drawn
// (not that of the one who looks), where the beam of a rail went through a
// body, and what a blast throws of what lies around.

// What the cgame hands the gibbing (player/gibbed):
//   origin, velocity  the body, and how fast it was going
//   blast             the push of the blast that tore it, in u/s; 0 without one
//   dir, angles       where the body faced, and its yaw
//   parentheight      how tall it stood: 56 standing, 24 crouched
//   parentlying       -1 for a corpse on its back, 1 on its face, 0 standing
//   parentfrozen      1 when the body was frozen
//   color             the color of its blood; of a frozen body the color it
//                     is drawn in as frozen (cg_teamFrozenColor,
//                     cg_enemyFrozenColor)
// What a hit on a body hands (player/hitBlood): origin, the hit; dir, the
// way out of the body there; parentweapon; parentfrozen; color, the blood as
// the player set it; parentsize, which blood that is (0 the mod's, 1 the old
// one, 2 the mod's without picmip, 3 the alternative one); parentwidth, 1
// when it is the body of the one who looks. What drips from the wound
// (player/hitDrops): origin, the wound; parentweapon; color. What a rail
// hands (player/railBlood): origin, where the blood comes out of the far
// side of the body; dir, the way of the beam; color.
//
// How it is written, as in every FX script: one command on a line of its own.
// The numbers a command takes are read to the end of the line, so a } that
// closes a block goes on a line of its own too.


//haste/speed trail
//input: origin
player/haste {
	interval 0.1 {
		shader		hasteSmokePuff
		emitter 0.5 {
			size	6 + 10 * wave( 0.5  * lerp )
			alphaFade	0
			sprite	cullNear
		}
	}
}

//teleport in effect
//input: origin
player/teleportIn {
	//Show the fading spawn tube for 0.5 seconds
	model models/misc/telep.md3
	shader teleportEffect
	emitter 0.5 {
		colorFade 0
		anglesModel
	}
}

//teleport out effect
//input: origin
player/teleportOut {
	//Show the fading spawn tube for 0.5 seconds
	model	models/misc/telep.md3
	shader	teleportEffect
	emitter 0.5 {
		colorFade 0
		anglesModel
	}
}


//A body torn apart. This says only which kind of pieces it is to be: the
//work is in the scripts it calls. Have it another way, and it is said here.
//input: origin, velocity, blast, dir, angles, parentheight, parentlying, parentfrozen, color
player/gibbed {
	if cg_newGibs = 2 {
		//ElectroGib. A frozen body falls to ice, as it does with the built-in one
		if parentfrozen {
			script player/gibbedFrozen
		} else {
			script player/electroGib
		}
	} elif parentfrozen {
		script player/gibbedFrozen
	} elif cg_newGibs = 1 {
		script player/gibbedTumble
	} else {
		script player/gibbedClassic
	}
}

//The nine pieces, each off the place it has in the body, thrown with the
//speed of the body and, when one tore it apart, with the blast. In flight
//every piece turns by its speed.
//v30 says what they are: 0 flesh, that bleeds; 1 ice.
//input: origin, velocity, blast, dir, angles (the yaw), parentheight, parentlying, color
player/common/pieces {
	//across the body: to its right
	clear v2
	v20 dir1
	v21 0 - dir0

	repeat 9 {
		//Where a piece sits in a standing body: its height as a share of the
		//body, 0 at the feet and 1 at the top of the head, and its place across
		//the body, to the right and to the front, as shares of half its width.
		//In the order the stock gibs go: head, abdomen, arm, chest, fist, foot,
		//forearm, intestine, leg
		vectorList v0 floor(loop * 9 + 0.5) {
			0.95 0 0.2    0.62 0 0    0.65 0.75 0    0.8 0 0    0.47 0.7 0.15
			0.06 -0.5 0.4    0.55 -0.7 0.1    0.55 0 0    0.3 0.45 0
		}
		//How hard a blast throws it by its size: a small piece flies faster
		//than a big one. And how it hangs in the body: pitch and roll
		vectorList v1 floor(loop * 9 + 0.5) {
			1.24 0 0    0.94 0 0    1.04 45 70    0.91 0 0    1.46 -80 0
			1.24 -45 0    1.15 -75 -90    1.46 -15 -30    0.94 15 0
		}

		//the stock pieces; the head is a skull or a brain
		modellist floor(loop * 9 + 0.5) {
			models/gibs/skull.md3
			models/gibs/abdomen.md3
			models/gibs/arm.md3
			models/gibs/chest.md3
			models/gibs/fist.md3
			models/gibs/foot.md3
			models/gibs/forearm.md3
			models/gibs/intestine.md3
			models/gibs/leg.md3
		}
		if loop < 0.06 { modellist rand * 2 { models/gibs/skull.md3 models/gibs/brain.md3 } }

		//Where it comes off the body. Standing, its place in the box of the
		//body; crouched, the same shares of a body 24 tall. A corpse lies on the
		//ground, as long as the body is: the height of a piece is the way along
		//the ground then, from the feet towards the head, by parentlying
		copy parentOrigin origin
		addScale origin v2 origin v01 * 15
		if parentlying {
			addScale origin dir origin (v00 - 0.5) * 56 * parentlying
			origin2 parentorigin2 - 16 + v02 * 4
			//the ends of a corpse can lie in a wall: a piece there stays with the body
			solid t2 origin
			if t2 { copy parentOrigin origin }
		} else {
			//how tall the body stood; of the usual height when nothing says
			//(fxFire hands no body)
			t0 parentheight
			if t0 < 1 {
				t0 56
			}
			addScale origin dir origin v02 * 15
			origin2 parentorigin2 - 24 + v00 * t0
		}

		//With the speed of the body, and a burst the same on every axis. Without
		//a blast the pieces hop up, as the stock ones; with one it throws each
		//by its size, and the body is taken to have had its speed from before
		velocity0 crand * 250
		velocity1 crand * 250
		velocity2 crand * 250
		if parentblast = 0 {
			velocity2 velocity2 + 250
		}
		add parentVelocity velocity velocity
		addScale velocity parentBlast velocity v10

		//It hangs in the body as the table says, and turns in flight by its
		//speed: 0.7 degrees a second for every u/s, mainly about one axis. The
		//other two take 0.375 of that, which looks like a piece tumbling rather
		//than spinning
		pitch v11
		yaw parentyaw
		roll v12
		t0 velocity * 0.7
		t1 floor(rand * 3)
		t2 (0.375 + 0.625 * (t1 = 0)) * t0 * crand
		t3 (0.375 + 0.625 * (t1 = 1)) * t0 * crand
		v22 (0.375 + 0.625 * (t1 = 2)) * t0 * crand

		//Ice, as the frozen body itself is drawn: the shader the player asks
		//for (cg_freezeShader, 1 to 3), in the color of a frozen body (color)
		if v30 {
			shaderList cg_freezeShader - 1 {
				textures/effects/frozen
				textures/effects/frozenNew
				textures/effects/frozenNew2
			}
		}
		emitter 5 + rand * 3 {
			moveBounce 400 0.6
			turn t2 t3 v22
			//a piece of a body: a blast throws it by its size (v10)
			gib v10
			anglesModel

			//where it lies still it sinks into the ground in the second before it goes
			if velocity < 1 {
				origin2 origin2 - 16 * clip(1 - (1 - lerp) * life)
			}

			//From the ice steam rises, while it flies and while it lies: a puff
			//every 0.15 s, that goes up, grows and thins out
			if v30 {
				interval 0.15 {
					origin0 origin0 + crand * 7
					origin1 origin1 + crand * 7
					clear velocity
					velocity2 30 + rand * 25
					color 1 1 1
					shader smokePuff
					rotate rand * 360
					emitter 1.6 {
						moveGravity 0
						size 9 + 17 * lerp
						alpha 0.55 - 0.55 * lerp
						sprite cullNear
					}
				}
			}

			//Blood behind it until the first bounce: a puff every 0.15 s, and
			//the faster it flies the more often, down to every 0.075 s. A puff
			//leaves the piece with its speed and glides on until the air stops
			//it, then settles
			if (bounced = 0) & (v30 = 0) {
				if cg_oldBlood { shader bloodTrail } else { shaderList rand * 2 { beBloodTrail beBloodTrail2 } }
				rotate rand * 360
				interval 0.075 + 0.075 * clip(1200 / velocity - 1) {
					push velocity
					scale velocity velocity 0.075
					emitter 2 {
						moveDrag 0.15 40 0
						size 20 * lerp + 16 * (1 - lerp)
						alphaFade 0
						sprite cullNear
					}
					pop velocity
				}
			}

			impact 30 {
				//how hard it went into what it hit
				t0 0 - (velocity0 * dir0 + velocity1 * dir1 + velocity2 * dir2)
				if v30 = 0 {
					//Half the pieces splat when they first land, and none after
					if bounced = 0 {
						if rand < 0.5 {
							soundList { sound/player/gibimp1.wav sound/player/gibimp2.wav sound/player/gibimp3.wav }
						}
					}
					//The first landing always stains. A later one stains again
					//only where the piece still hits hard
					if (bounced = 0) | (t0 >= 300) {
						//The stain grows with the force of the hit: half the
						//stock one at a touch, the stock one at 500 u/s, at most
						//1.6 times it. With cg_gibs 2 they are twice the size
						v20 1 + (cg_gibs = 2)
						t1 0.5 + 0.5 * t0 / 500
						t1 t1 - (t1 - 1.6) * clip((t1 - 1.6) * 1000000)
						size (16 + rand * 31) * t1 * v20
						rotate rand * 360
						if cg_oldBlood { shader bloodMark } else { shader beBloodMark }
						decal alpha

						//Harder than 600 u/s the blood flies out of the stain
						//too: one droplet more every 200 u/s, five at the most,
						//three more with cg_gibs 2. They land around the stain,
						//as far as the hit is hard
						t2 floor(clip((clip(t0 / 2000) * 2000 - 600) / 1000) * 5) + (cg_gibs = 2) * 3
						random v0
						v21 v00 * dir0 + v01 * dir1 + v02 * dir2
						subScale v0 dir v0 v21
						normalize v0
						copy origin v1
						repeat t2 {
							copy v1 origin
							addScale origin v0 origin (0.4 + 0.6 * rand) * (20 + clip(t0 / 2000) * 100)
							size (4 + rand * (3 + clip(t0 / 2000) * 8)) * v20
							rotate rand * 360
							decal alpha
						}
					}
				}
			}
		}
	}
}

//The pieces of a body that stayed whole until now (cg_newGibs 1): flesh that
//bleeds, and a blast throws them where it goes.
player/gibbedTumble {
	clear v3
	script player/common/pieces
}

//A frozen body: the same pieces as ice. No blood comes from them, they fall
//and lie where they land, and steam rises from them.
player/gibbedFrozen {
	clear v3
	v30 1
	script player/common/pieces
}

//The stock burst (cg_newGibs 0): nine pieces off the middle of the body,
//straight up and aside, whatever pushed the body. They do not turn. The blood
//is the stock one: a stain the size the stock one has, where a piece first
//lands, and a trail of puffs that stay where they are made and settle.
player/gibbedClassic {
	repeat 9 {
		modellist floor(loop * 9 + 0.5) {
			models/gibs/skull.md3
			models/gibs/abdomen.md3
			models/gibs/arm.md3
			models/gibs/chest.md3
			models/gibs/fist.md3
			models/gibs/foot.md3
			models/gibs/forearm.md3
			models/gibs/intestine.md3
			models/gibs/leg.md3
		}
		if loop < 0.06 { modellist rand * 2 { models/gibs/skull.md3 models/gibs/brain.md3 } }

		copy parentOrigin origin
		velocity0 crand * 250
		velocity1 crand * 250
		velocity2 250 + crand * 250

		emitter 5 + rand * 3 {
			moveBounce 400 0.6
			anglesModel

			if velocity < 1 {
				origin2 origin2 - 16 * clip(1 - (1 - lerp) * life)
			}

			//a puff every 0.15 s, until the first bounce
			if bounced = 0 {
				if cg_oldBlood { shader bloodTrail } else { shaderList rand * 2 { beBloodTrail beBloodTrail2 } }
				rotate rand * 360
				interval 0.15 {
					push velocity
					clear velocity
					emitter 2 {
						moveGravity 0
						origin2 origin2 - 40 * lerp
						size 20 * lerp + 16 * (1 - lerp)
						alphaFade 0
						sprite cullNear
					}
					pop velocity
				}
			}

			impact 30 {
				//the stock stain, where a piece first lands; four with cg_gibs 2.
				//Half the pieces splat
				if bounced = 0 {
					if rand < 0.5 {
						soundList { sound/player/gibimp1.wav sound/player/gibimp2.wav sound/player/gibimp3.wav }
					}
					if cg_oldBlood { shader bloodMark } else { shader beBloodMark }
					rotate rand * 360
					if cg_gibs = 2 {
						repeat 4 {
							origin0 origin0 + crand * 16
							origin1 origin1 + crand * 16
							origin2 origin2 + crand * 4
							size 32 + rand * 63
							rotate rand * 360
							decal alpha
						}
					} else {
						size 16 + rand * 31
						decal alpha
					}
				}
			}
		}
	}
}

//ElectroGib (cg_newGibs 2): a flash, and the body bursts into glowing spheres
//that bounce once and burn where they land, with a spark behind every one.
//input: origin, blast
player/electroGib {
	//Up, and along the blast. Straight down it is not to go: the body was
	//thrown from above
	copy parentBlast dir
	normalize dir
	if dir < 0.001 { clear dir }
	if dir2 < -0.99 { clear dir }
	dir2 dir2 + 0.6
	normalize dir

	//the flash
	origin2 origin2 + 16
	shader osp2/electroFlash
	emitter 0.5 {
		size 42 * lerp + 30
		alphaFade 0
		sprite cullNear
	}

	//the spheres: a second, and gone
	repeat 15 {
		copy parentOrigin origin
		clear velocity
		addScale velocity dir velocity 600 + crand * 250
		velocity0 velocity0 + crand * 250
		velocity1 velocity1 + crand * 250
		model models/gibs/sphere.md3
		emitter 1 {
			moveBounce 400 0.6
			anglesModel

			//a spark every 0.05 s behind it, until it first lands
			if bounced = 0 {
				interval 0.05 {
					push velocity
					clear velocity
					velocity2 40
					shader osp2/electroTracer
					rotate 0
					emitter 0.333 {
						size 3.5
						alphaFade 0
						sprite cullNear
					}
					pop velocity
				}
			}

			impact 20 {
				//where it first lands it burns the ground, and half of them clack
				if bounced = 0 {
					shader gfx/damage/burn_med_mrk
					size 5
					rotate rand * 360
					decal
					if rand < 0.5 {
						soundList {
							sound/osp2/electro/electrogib_bounce_01.wav
							sound/osp2/electro/electrogib_bounce_02.wav
							sound/osp2/electro/electrogib_bounce_03.wav
							sound/osp2/electro/electrogib_bounce_04.wav
						}
					}
				}
			}
		}
	}

	//and a spray of sparks from where the body was
	repeat 15 {
		origin0 parentorigin0 + crand * 30
		origin1 parentorigin1 + crand * 30
		scale dir velocity 187.5
		velocity2 125 + crand * 75
		shader osp2/electroTracer
		rotate 0
		emitter 1 {
			size 3.5
			alphaFade 0
			sprite cullNear
		}
	}
}

//A drop of blood knocked out of a body. velocity is its whole way and size
//how big it is: the air takes its speed in a quarter of a second, gravity has
//it all along, and where it meets the world it ends. t2 says whether it is
//one to leave a stain: of about its own size again.
player/common/bloodDrop {
	if cg_oldBlood { shader bloodTrail } else { shaderList rand * 2 { beBloodTrail beBloodTrail2 } }
	rotate rand * 360
	emitter 2 {
		moveDrag 0.25 0 400
		sprite cullNear
		impact 0 {
			if t2 {
				if cg_oldBlood { shader bloodMark } else { shader beBloodMark }
				size size * 1.5 + 0.5 + rand * 1.5
				rotate rand * 360
				decal alpha
			}
		}
	}
}

//What a hit leaves on the skin of the body it went into: a spot of blood for
//half a second, as the built-in one. On a frozen body, which is ice and does
//not bleed, the hit crackles instead (player/common/electricHit). The shader
//is the blood the player asks for (parentsize), in its color (color); the
//alternative blood is the larger spot.
//input: origin (the hit), dir, parentweapon, parentfrozen, parentsize, parentwidth, color
player/hitBlood {
	if parentfrozen {
		script player/common/electricHit
	} else {
		shaderList parentsize {
			beBloodExplosion
			bloodExplosion
			beBloodExplosionNoPicMip
			bloodExplosionNew
		}
		size 14 + 10 * (parentsize = 3)
		rotate rand * 360
		emitter 0.5 {
			if parentwidth {
				sprite thirdPerson
			} else {
				sprite
			}
		}
	}
}

//A hit on a frozen body: ice does not bleed, the hit crackles. A flash, a
//ball of electricity, and sparks off the surface.
//input: origin (the hit), dir (the way out of the body there)
player/common/electricHit {
	//the flash
	shader osp2/electroFlash
	emitter 0.25 {
		size 14 + 26 * lerp
		alphaFade 0
		sprite cullNear
	}
	//the ball
	shaderClear
	model models/gibs/sphere.md3
	size 1
	emitter 0.3 {
		anglesModel
	}
	//sparks off the surface
	repeat 8 {
		wobble dir v0 60
		scale v0 velocity 150 + rand * 250
		shader osp2/electroTracer
		rotate 0
		emitter 0.35 {
			moveDrag 0.15 0 400
			size 4
			alphaFade 0
			sprite cullNear
		}
	}
}

//What drips out of the wound of a hit of any weapon but the rail. It does not
//fly: it comes out of the wound in drops, one after another, and falls. Every
//drop leaves a stain. A rail has its own (player/railBlood), and with the
//stock pieces and with the ElectroGib a hit bleeds none, as the built-in one.
//Nothing drips from a frozen body: the cgame does not ask then.
//input: origin (the wound), parentweapon, color
player/hitDrops {
	if cg_newGibs = 1 {
		//machinegun, shotgun and lightning 2 drops; plasma 3; rocket, grenade
		//and BFG 6. The numbers are those of the weapons of the game
		t1 0
		if (parentweapon = 2) | (parentweapon = 3) | (parentweapon = 6) {
			t1 2
		}
		if parentweapon = 8 {
			t1 3
		}
		if (parentweapon = 5) | (parentweapon = 4) | (parentweapon = 9) {
			t1 6
		}
		t2 1
		//about the wound, and each its own little way: aside by 3 units at the
		//most and up or down by one, so that they do not all land in one point
		repeat t1 {
			origin0 parentorigin0 + crand * 2
			origin1 parentorigin1 + crand * 2
			origin2 parentorigin2 + crand * 1.5
			velocity0 crand * 3
			velocity1 crand * 3
			velocity2 crand
			size 1.6 + rand * 0.6
			delay loop * 0.045 * t1
			script player/common/bloodDrop
		}
	}
}

//The stream a rail knocks out of the far side of a body, along the beam: the
//first drop out flies farthest and is the fattest, the last leaves 70 ms
//later, half as far and thin. Small drops ahead of the stream fly on further
//and wider. Every third leaves a stain.
//input: origin (where it comes out), dir (the way of the beam), color
player/railBlood {
	//Across the beam, and upright. The first drop flies 125 units: the kick
	//of the hit and the speed it leaves the wound with, over the quarter of a
	//second the air takes to stop it
	perpendicular dir v2
	rotateAround v2 dir v3 90

	//eighteen, one every 4 ms: the stream thins out towards the wound
	repeat 18 {
		t3 floor(loop * 18 + 0.5)
		t3 t3 - 3 * floor(t3 / 3)
		t2 1 - clip(t3)
		copy dir v0
		addScale dir v2 v0 crand * 0.07
		addScale v0 v3 v0 crand * 0.07
		normalize v0
		scale v0 velocity 125 * (1 - 0.5 * loop) * (0.85 + 0.3 * rand)
		size 3.4 - 1.4 * loop + 0.4 * rand
		delay loop * 0.07
		script player/common/bloodDrop
	}

	//and eight small ones ahead of the stream, wider
	repeat 8 {
		t3 floor(loop * 8 + 0.5)
		t3 t3 - 3 * floor(t3 / 3)
		t2 1 - clip(t3)
		copy dir v0
		addScale dir v2 v0 crand * 0.21
		addScale v0 v3 v0 crand * 0.21
		normalize v0
		scale v0 velocity 125 * (1 + 0.5 * rand)
		size 1.4 + 0.8 * rand
		delay rand * 0.02
		script player/common/bloodDrop
	}
}


//For trying the scripts from the console: fxFire test/wallhack

//A sprite that is seen through walls. That is the depth hack of the player
//x-ray, and only where the x-ray is allowed: with cg_playerXray's feature on.
test/wallhack {
	shader sprites/balloon3
	size 24
	sprite wallhack
}

//A burst of sparks that fall and fade
test/burst {
	colorHue 0.5 + 0.2 * rand
	repeat 20 {
		random v0
		scale v0 velocity 300
		size 3
		width 2
		shader flareShader
		emitter 1 + rand {
			moveGravity 400
			colorFade 0.7
			Spark
		}
	}
}
