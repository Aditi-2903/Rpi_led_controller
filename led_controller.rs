use std::fs::{File, OpenOptions};
use std::io::{Read, Write};
use std::thread;
use std::time::Duration;

const DEVICE_PATH: &str = "/dev/project";

fn read_speed() -> Result<i32, std::io::Error> {
    let mut file = File::open(DEVICE_PATH)?;
    let mut buffer = String::new();
    file.read_to_string(&mut buffer)?;
    let speed = buffer.trim().parse::<i32>().unwrap_or(0);
    Ok(speed)
}

fn write_duty_cycles(duty1: i32, duty2: i32) -> Result<(), std::io::Error> {
    let mut file = OpenOptions::new()
        .write(true)
        .open(DEVICE_PATH)?;
    let command = format!("{} {}\n", duty1, duty2);
    file.write_all(command.as_bytes())?;
    Ok(())
}

fn map_speed_to_brightness(speed: i32) -> (i32, i32) {
    let duty1: i32;
    let duty2: i32;

    if speed == 0 {
        duty1 = 0;
        duty2 = 0;
    } else if speed < 7 {
        duty1 = 25;
        duty2 = 0;
    } else if speed < 15 {
        duty1 = 50;
        duty2 = 0;
    } else if speed < 23 {
        duty1 = 75;
        duty2 = 0;
    } else if speed < 28 {
        duty1 = 100;
        duty2 = 0;
    } else if speed < 35 {
        duty1 = 100;
        duty2 = 25;
    } else if speed < 43 {
        duty1 = 100;
        duty2 = 50;
    } else if speed < 50 {
        duty1 = 100;
        duty2 = 75;
    } else {
        duty1 = 100;
        duty2 = 100;
    }
    (duty1, duty2)
}

fn main() {
    println!("    LED Controller - Speed Ranges");

    loop {
        match read_speed() {
            Ok(speed) => {
                let (duty1, duty2) = map_speed_to_brightness(speed);

                match write_duty_cycles(duty1, duty2) {
                    Ok(_) => {
                        println!("Speed: {:3} presses/10sec | LED1: {:3}% | LED2: {:3}%",
                                 speed, duty1, duty2);
                    }
                    Err(e) => {
                        eprintln!("Error writing: {}", e);
                    }
                }
            }
            Err(e) => {
                eprintln!("Error reading: {}", e);
            }
        }

         thread::sleep(Duration::from_secs(1));
    }
}